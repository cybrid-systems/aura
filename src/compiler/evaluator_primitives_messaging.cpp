// evaluator_primitives_messaging.cpp — P0 step 16: messaging / fiber / channel primitives
// aura.compiler.evaluator module partition; registered via evaluator_ctor.cpp.
module;
#include "core/scale_constants.hh"
#include "runtime_shared.h"
#include "prim_registrar_scaffold.hh" // #5414: register_prim + PrimSpec (fiber:sleep)
#include "core/diag_print.hh"         // #4936 eprintln_nothrow
#include "messaging_bridge.h"
#include "compiler/process_exit.hh" // Issue #5436: exit status for the drain
#include "security_capabilities.h"
#include "core/fiber_context.hh" // Issue #4716: fiber-local execution context
#include "serve/fiber.h"
#include "serve/scheduler.h"
#include "core/allocator_reclaim.hh"
#include <malloc.h>
#include "serve/multi_fiber_mailbox.h"
#include "serve/parallel_orch.h"
#include "observability_metrics.h"
#include "hash_meta.h"
#include "channel_id.hh"                // Issue #4854: tagged channel ids for GC reclaim
#include "fiber_result_roots.hh"        // Issue #4710: fiber:join result roots
#include "codec_inflight_roots.hh"      // Issue #5294: decode roots while a payload is built
#include "gc_roots.hh"                  // Issue #6135: Rooted<EvalValue> / RootSpan for codec
#include "tw_plain_park.h"              // Issue #5274: certified park across a blocking wait
#include "observability/aura_probes.hh" // Issue #5409: USDT channel probes
#include "core/perf_obs.hh"             // Issue #5720: fiber blocking duration observability
#include "core/request_arena.hh"
#include "core/moving_densify_health.hh" // Issue #5714: request-level arena write barriers & fiber wrap
#include <pthread.h>
#include <unistd.h>
#include "core/ownership.hh" // #4936 opaque_ptr
module aura.compiler.evaluator;
import std;
import aura.compiler.value;
import aura.core.arena;
// Issue #5274: a channel wait must not keep the mutation hold.
extern "C" int aura_mutation_hold_release_before_block() noexcept;
// Issue #5535: bump the queue generation while ch.mtx is held. Defined in
// evaluator_gc.cpp. Lock order is ch.mtx, then the memo mutex.
extern "C" void aura_channel_note_queue_mutated(const void* channel);
extern "C" void aura_channel_queue_memo_erase(const void* channel);
// Issue #5274: the tree-walker segment of a thread parked in one of the waits
// below is certified markable for the length of the wait (tw_plain_park.h).
using aura::compiler::TwPlainPark;
// Issue #4768: body-liveness for the file-heap sweep gate (runtime_ssot.cpp).
extern "C" void aura_fiber_body_enter() noexcept;
extern "C" void aura_fiber_body_exit() noexcept;
extern "C" int aura_fiber_bodies_running_other() noexcept;
extern "C" void aura_tw_blocked_wait_keep_pairs_begin() noexcept;
extern "C" void aura_tw_blocked_wait_keep_pairs_end() noexcept;
// Issue #4758: publish a CLI thread body before std::thread so a sweep on
// the spawner cannot run across thread startup. Dropped once, by whichever
// side observes that the thread did not start or the body has entered.
extern "C" void aura_fiber_spawn_starting_begin() noexcept;
extern "C" void aura_fiber_spawn_starting_end() noexcept;
extern "C" int aura_fiber_spawn_starting() noexcept;
extern "C" std::int64_t aura_active_fiber_private_frames_probe() noexcept;
namespace aura::compiler::primitives_detail {
using EvalValue = types::EvalValue;
using PrimRegistrar = std::function_ref<void(std::string, PrimFn)>;
// Issue #918 Phase 1: explicit using-declarations (no `using namespace`).
using types::as_bool;
using types::as_cell_id;
using types::as_closure_id;
using types::as_float;
using types::as_hash_idx;
using types::as_int;
using types::as_pair_idx;
using types::as_primitive_slot;
using types::as_string_idx;
using types::as_vector_idx;
using types::EvalValue;
using types::is_bool;
using types::is_cell;
using types::is_closure;
using types::is_error;
using types::is_float;
using types::is_hash;
using types::is_int;
using types::is_pair;
using types::is_primitive;
using types::is_string;
using types::is_vector;
using types::is_void;
using types::make_bool;
using types::make_cell;
using types::make_closure;
using types::make_error;
using types::make_float;
using types::make_hash;
using types::make_int;
using types::make_pair;
using types::make_primitive;
using types::make_string;
using types::make_vector;
using types::make_void;
// Issue #4778: defined in evaluator_primitives_workspace.cpp.
void workspace_driver_release_fiber(std::uint64_t fiber_id) noexcept;
namespace {
    struct FiberResult {
        std::shared_ptr<std::optional<EvalValue>> value;
        bool ready = false;
    };
    std::unordered_map<int64_t, FiberResult> s_fiber_results;
    // Issue #4839: join is idempotent. The registry entry is erased on the
    // first join (it owns the result and the worker handle), so a second
    // join used to find nothing and block on the cv forever (thread
    // backend) or return () (scheduler backend). Keep the published value
    // per (Evaluator, fid) so every later join returns the same value (or
    // the same error value for a body that raised).
    // Issue #4854: the #4839 repeated-join cache must be bounded. It held
    // every joined fiber's value for the process lifetime, and (gc-heap)
    // walked the whole map as roots: ~88 B/fiber leaked and every sweep got
    // slower. Keep the most recent joins only; older repeat joins return
    // void like a missing result.
    inline constexpr std::size_t kFiberJoinedCacheCap = 1024;
    std::unordered_map<const void*, std::unordered_map<int64_t, EvalValue>> s_fiber_joined;
    std::unordered_map<const void*, std::deque<int64_t>> s_fiber_joined_order;
    std::mutex s_fiber_results_mtx;
    std::condition_variable s_fiber_results_cv;
    // ---- Issue #4708: single-fiber cooperative cancellation ----
    // (fiber:cancel f) requests cancellation of ONE fiber by id. The
    // request is *cooperative*: the target observes it at its next
    // safepoint -- (fiber:yield), the fiber-parking channel prims, and
    // the fiber:join wait -- and raises the catchable 'fiber-cancelled'
    // condition there, so try/catch cleanup can run and a join on the
    // cancelled fiber returns instead of waiting to the 200s ceiling.
    //
    // A request is delivered AT MOST ONCE per request (kPending ->
    // kDelivered). A second (fiber:cancel f) re-arms it, so a body that
    // catches the condition and keeps running can be interrupted again.
    // A body that never reaches a safepoint cannot be interrupted --
    // the same documented limitation as the #2153 cooperative protocol
    // (there is no async unwind across a mid-turn block).
    enum class FiberCancelState : std::uint8_t { kNone = 0, kPending = 1, kDelivered = 2 };
    std::mutex s_fiber_cancel_mtx;
    std::unordered_map<int64_t, FiberCancelState> s_fiber_cancel;
    // Fast-path guard for the common no-cancel case: safepoints poll every
    // 1 ms in idle polling fibers, and a mutex+hash lookup there dominated
    // the idle CPU. Counts entries in kPending state.
    std::atomic<std::uint64_t> g_fiber_cancel_pending{0};
    // Thread-backend current body id. Scheduler fibers answer through
    // aura::serve::g_current_fiber instead (current_fiber_body_id).
    thread_local std::int64_t s_tls_fiber_body_id = 0;
    // The fiber body running on this thread, 0 outside a body.
    std::int64_t current_fiber_body_id() {
        if (aura::serve::g_current_fiber)
            return static_cast<std::int64_t>(aura::serve::g_current_fiber->id());
        return s_tls_fiber_body_id;
    }
} // namespace
// Issue #4778: the fiber body running on this thread (scheduler fiber id or
// CLI thread-backend body id), 0 on the host. Read by the workspace driver
// claim in evaluator_primitives_workspace.cpp.
std::int64_t fiber_body_id() noexcept {
    return current_fiber_body_id();
}
// #5064: file-mode diagnostics must not rewrite a fiber body's error value.
// The CLI thread backend does not set g_current_fiber, so aura_fiber_current_id
// stays 0 there; this reads the same id the cancel safepoint uses.
extern "C" int aura_fiber_body_active() noexcept {
    return fiber_body_id() != 0 ? 1 : 0;
}
// Issue #5716: non-destructive peek and destructive take of pending fiber
// cancellation for non-blocking socket IO / wait-fd safepoints.
extern "C" int aura_fiber_cancel_peek_current() noexcept {
    const auto fid = current_fiber_body_id();
    if (fid != 0 && g_fiber_cancel_pending.load(std::memory_order_acquire) != 0) {
        std::scoped_lock<std::mutex> lock(s_fiber_cancel_mtx);
        auto it = s_fiber_cancel.find(fid);
        if (it != s_fiber_cancel.end() && it->second == FiberCancelState::kPending)
            return 1;
    }
    if (aura::serve::g_current_fiber != nullptr &&
        aura::serve::g_current_fiber->is_cancel_requested())
        return 1;
    return 0;
}
extern "C" int aura_fiber_cancel_take_current() noexcept {
    bool cancelled = false;
    const auto fid = current_fiber_body_id();
    if (fid != 0 && g_fiber_cancel_pending.load(std::memory_order_acquire) != 0) {
        std::scoped_lock<std::mutex> lock(s_fiber_cancel_mtx);
        auto it = s_fiber_cancel.find(fid);
        if (it != s_fiber_cancel.end() && it->second == FiberCancelState::kPending) {
            it->second = FiberCancelState::kDelivered;
            g_fiber_cancel_pending.fetch_sub(1, std::memory_order_release);
            cancelled = true;
        }
    }
    if (!cancelled && aura::serve::g_current_fiber != nullptr &&
        aura::serve::g_current_fiber->is_cancel_requested())
        cancelled = true;
    return cancelled ? 1 : 0;
}
// #5066: 0 keeps the historical unlimited thread-per-fiber default.
// Called from aura_main once --worker-threads has been parsed. Module
// scope so the CLI entry point and the anonymous-namespace permit share it.
std::atomic<int> s_cli_body_limit{0};
extern "C" void aura_set_cli_fiber_body_limit(int n) noexcept {
    s_cli_body_limit.store(n > 0 ? n : 0, std::memory_order_release);
}
// Issue #5919: live OS threads running CLI thread-backend fiber bodies, and
// the optional cap (`--fiber-threads=N` / AURA_FIBER_THREADS). The thread
// backend creates one std::thread per fiber, so a server that accepts one
// connection per fiber grows its thread count with the client count. 0 keeps
// the historical unlimited default; a positive cap makes fiber:spawn answer
// #f once the live thread count is at the cap (the caller, e.g. a webhook /
// websocket accept loop, already treats #f as busy).
std::atomic<int> s_cli_thread_fiber_live{0};
std::atomic<int> s_cli_thread_fiber_max{0};
extern "C" void aura_set_cli_thread_fiber_max(int n) noexcept {
    s_cli_thread_fiber_max.store(n > 0 ? n : 0, std::memory_order_release);
}
namespace {
    // Arm cancellation for fid. Always re-arms (kDelivered -> kPending).
    void fiber_cancel_request(int64_t fid) {
        if (fid == 0)
            return;
        std::scoped_lock<std::mutex> lock(s_fiber_cancel_mtx);
        auto& state = s_fiber_cancel[fid];
        if (state != FiberCancelState::kPending) {
            state = FiberCancelState::kPending;
            g_fiber_cancel_pending.fetch_add(1, std::memory_order_release);
        }
    }
    // One-shot: consume a pending request. True iff this call is the
    // first safepoint to observe the request.
    bool fiber_cancel_take(int64_t fid) {
        if (fid == 0 || g_fiber_cancel_pending.load(std::memory_order_acquire) == 0)
            return false;
        std::scoped_lock<std::mutex> lock(s_fiber_cancel_mtx);
        auto it = s_fiber_cancel.find(fid);
        if (it == s_fiber_cancel.end() || it->second != FiberCancelState::kPending)
            return false;
        it->second = FiberCancelState::kDelivered;
        g_fiber_cancel_pending.fetch_sub(1, std::memory_order_release);
        return true;
    }
    // Drop all bookkeeping for a finished/joined fiber.
    void fiber_cancel_forget(int64_t fid) {
        std::scoped_lock<std::mutex> lock(s_fiber_cancel_mtx);
        auto it = s_fiber_cancel.find(fid);
        if (it != s_fiber_cancel.end()) {
            if (it->second == FiberCancelState::kPending)
                g_fiber_cancel_pending.fetch_sub(1, std::memory_order_release);
            s_fiber_cancel.erase(it);
        }
    }
    // The catchable condition a cancelled fiber observes. Single source
    // so every safepoint reports the same payload (Agents match on it).
    // Takes the standard primitive error channels by reference: the
    // Evaluator members are private and this is not a friend function
    // (only the register_* entries are), so callers pass them through.
    // The catchable condition a cancelled fiber observes. Marked as a user
    // error (#4909): cancellation is a cooperative condition the program
    // handles, like (error ...), not a type error. File mode otherwise
    // prints it as "type error:" and a fiber-local try/catch that was
    // stringified before the handler ran could not match the payload in
    // docs/stdlib/fiber-cancel.md (#5064).
    // Heap and the error store are private. Callers inside the register
    // lambdas pass them; this function only calls the public mark_user_error.
    template <typename Heap>
    EvalValue fiber_cancel_condition_value(Evaluator& ev, Heap& string_heap,
                                           std::vector<EvalValue>& error_values,
                                           std::atomic<std::uint64_t>* error_counter) {
        auto err = make_primitive_error(string_heap, error_values,
                                        "fiber-cancelled: cancel requested via (fiber:cancel)",
                                        error_counter);
        ev.mark_user_error(err);
        return err;
    }
    // The condition a cancelled body observes at a safepoint. Returns
    // nullopt when this body has no pending request.
    template <typename Heap>
    std::optional<EvalValue> fiber_cancel_safepoint(Evaluator& ev, Heap& string_heap,
                                                    std::vector<EvalValue>& error_values,
                                                    std::atomic<std::uint64_t>* error_counter) {
        bool cancelled = fiber_cancel_take(current_fiber_body_id());
        // Issue #4724: orch:scope-cancel-all (and watch_all stall-cancel)
        // arm Fiber::request_cancel(), a different surface from the
        // (fiber:cancel f) pending map above. The cooperative safepoint is
        // the one place a body observes cancellation, so both faces must be
        // consumed here: otherwise a scope body that keeps calling
        // fiber:yield ran to completion and the following scope-join-all
        // timed out on it (cancel reported cancelled-count but stopped
        // nothing).
        if (!cancelled && aura::serve::g_current_fiber != nullptr &&
            aura::serve::g_current_fiber->is_cancel_requested())
            cancelled = true;
        if (!cancelled)
            return std::nullopt;
        return fiber_cancel_condition_value(ev, string_heap, error_values, error_counter);
    }
    // Issue #4710: publish the registry's values as GC roots. A body's
    // return value is stored HERE and nowhere else until fiber:join
    // fetches and erases the entry, so without this provider the
    // evaluator's reclaim marks a finished fiber's (hash) table
    // unreachable, frees it, and the next mint reuses the slot: the
    // joiner reads an empty table (-1) or a sibling's table (two equal
    // values) instead of its own result.
    //
    // Both states are collected: a ready entry (the body published,
    // the join has not run) and a pending entry (the shared optional
    // already holds a value the body wrote before flipping ready).
    // Values here are this process's, and the mark is conservative —
    // an extra root only keeps a slot alive, it never frees one.
    std::size_t collect_fiber_result_roots(std::vector<std::int64_t>& out) {
        const auto before = out.size();
        std::scoped_lock<std::mutex> lock(s_fiber_results_mtx);
        for (const auto& entry : s_fiber_results) {
            const auto& slot = entry.second.value;
            if (!slot || !slot->has_value())
                continue;
            out.push_back(slot->value().val);
        }
        // Issue #4839: a joined result stays reachable for repeated joins.
        // #4936: GC roots; the order they are pushed in does not matter.
        for (const auto& joined_by_owner : s_fiber_joined | std::views::values)
            for (const auto& joined : joined_by_owner)
                out.push_back(joined.second.val);
        return out.size() - before;
    }
    // Issue #3394: joinable thread-fiber registry. Pre-#3394 the fallback
    // detached its worker, so an unjoined fiber could still be inside
    // ev.apply_closure while ~Evaluator tore down the workspace/arena →
    // use-after-free (PersistentChildVector OOB abort in
    // test_fiber_spawn_cli AC1, ~1/3 hit rate per abandoned spawn).
    // Workers are keyed by the globally-unique #2656 fid and tagged with
    // the owning Evaluator so ~Evaluator drains only its own fibers;
    // fiber:join joins + erases on successful result fetch.
    std::mutex s_thread_fiber_threads_mtx;
    std::unordered_map<std::int64_t, std::pair<const void*, std::thread>> s_thread_fiber_threads;
    std::atomic<std::uint64_t> g_thread_fiber_dtor_join_total{0};
    std::atomic<std::uint64_t> g_thread_fiber_dtor_abandon_total{0};
    // Issue #5446: a thread fiber whose body has exited but that nobody
    // joins. Before: its registry entry (a joinable std::thread, stack still
    // mapped) and its result root stayed until fiber:join or ~Evaluator,
    // about 104 kB of RSS per fiber, so a fire-and-forget server (one fiber
    // per request) grew without bound. The exiting thread now names itself in
    // the per-Evaluator queue below; the next fiber:spawn / fiber:join /
    // drain of that Evaluator joins the thread and releases the spawn-time
    // body pin. Only the result is kept for a later join, bounded like the
    // #4854 repeat-join cache: past the cap the oldest unjoined result is
    // dropped and its fiber:join answers void, as for any unknown id.
    inline constexpr std::size_t kFiberUnjoinedReadyCap = 1024;
    // guarded by s_thread_fiber_threads_mtx
    std::unordered_map<const void*, std::deque<std::int64_t>> s_thread_fiber_exited;
    // Fast empty check for the 1 ms idle sleep poll: no exited note means
    // reap_exited_thread_fibers needs no mutex/map lookup.
    std::atomic<std::uint64_t> g_thread_fiber_exited_pending{0};
    // guarded by s_fiber_results_mtx
    std::unordered_map<const void*, std::deque<std::int64_t>> s_fiber_unjoined_order;
    void note_thread_fiber_exited(const void* owner, std::int64_t fid) noexcept {
        try {
            std::scoped_lock<std::mutex> lock(s_thread_fiber_threads_mtx);
            s_thread_fiber_exited[owner].push_back(fid);
            g_thread_fiber_exited_pending.fetch_add(1, std::memory_order_release);
        } catch (...) {
            // [SILENCE-PRIM-#5446] best-effort at thread exit: without the
            // note the fiber is reclaimed by its join or by the drain.
        }
    }
    bool reap_exited_thread_fibers(Evaluator& ev) noexcept {
        if (g_thread_fiber_exited_pending.load(std::memory_order_acquire) == 0)
            return false;
        bool reaped = false;
        void* owner = static_cast<void*>(&ev);
        try {
            for (;;) {
                std::int64_t fid = 0;
                std::thread worker;
                {
                    std::scoped_lock<std::mutex> lock(s_thread_fiber_threads_mtx);
                    auto qit = s_thread_fiber_exited.find(owner);
                    if (qit == s_thread_fiber_exited.end())
                        return reaped;
                    auto& exited = qit->second;
                    while (!exited.empty() && fid == 0) {
                        const std::int64_t candidate = exited.front();
                        exited.pop_front();
                        g_thread_fiber_exited_pending.fetch_sub(1, std::memory_order_release);
                        auto it = s_thread_fiber_threads.find(candidate);
                        if (it == s_thread_fiber_threads.end())
                            continue; // joined or drained already
                        worker = std::move(it->second.second);
                        s_thread_fiber_threads.erase(it);
                        fid = candidate;
                    }
                    if (exited.empty())
                        s_thread_fiber_exited.erase(qit);
                }
                if (fid == 0)
                    return reaped;
                if (worker.joinable())
                    worker.join(); // the body has exited: back once the thread is gone
                reaped = true;
                // The body ran, so the pin taken at spawn is no longer
                // needed (idempotent: a later fiber:join releases again).
                aura_fiber_release_pending_body(owner, static_cast<std::uint64_t>(fid));
                ev.arm_file_heap_reclaim_trigger(/*force=*/false);
                std::scoped_lock<std::mutex> lock(s_fiber_results_mtx);
                auto& order = s_fiber_unjoined_order[owner];
                order.push_back(fid);
                while (order.size() > kFiberUnjoinedReadyCap) {
                    s_fiber_results.erase(order.front());
                    order.pop_front();
                }
            }
        } catch (...) {
            // [SILENCE-PRIM-#5446] the thread is joined at this point; a
            // fiber whose bookkeeping failed keeps its result root until
            // its join or the drain, as before.
        }
        return reaped;
    }
    // Issue #5446: an Evaluator that goes away takes the bookkeeping of its
    // unjoined fibers with it: their results are roots into its heaps.
    void forget_unjoined_fiber_results(const void* owner) noexcept {
        try {
            {
                std::scoped_lock<std::mutex> lock(s_thread_fiber_threads_mtx);
                auto exited_it = s_thread_fiber_exited.find(owner);
                if (exited_it != s_thread_fiber_exited.end()) {
                    const auto n = static_cast<std::uint64_t>(exited_it->second.size());
                    if (n != 0)
                        g_thread_fiber_exited_pending.fetch_sub(n, std::memory_order_release);
                    s_thread_fiber_exited.erase(exited_it);
                }
            }
            std::scoped_lock<std::mutex> lock(s_fiber_results_mtx);
            auto oit = s_fiber_unjoined_order.find(owner);
            if (oit == s_fiber_unjoined_order.end())
                return;
            for (const auto fid : oit->second)
                s_fiber_results.erase(fid);
            s_fiber_unjoined_order.erase(oit);
        } catch (...) {
            // [SILENCE-PRIM-#5446] teardown is best-effort.
        }
    }
    // Issue #2738 -> #4717: this was the WHOLE-BODY serialization mutex for
    // CLI thread-fallback fibers (they share one Evaluator). Issue #4717
    // removed that: bodies run concurrently, and the state they touch is
    // either per-body (fiber Context) or individually guarded. The mutex
    // survives as the NARROW commit lock the CLI MAIN thread takes around a
    // top-level form (the last writer that is not a fiber). A body never
    // acquires it, so bodies no longer serialize on it.
    //
    // Issue #2869: the body mutex must NOT be held while fiber:join waits for
    // a child on the same thread backend — the child needs that mutex to run.
    // Parent holding lock + join wait = classic deadlock (nested join hang).
    // TLS points at the owning unique_lock so join can unlock/relock around
    // the wait. Issue #4048 also sets this under Soft Ready --serve-async
    // denseness (shared Evaluator). Issue #4053: http-post unlocks via the
    // same TLS through DensenessBodyLockWaitGuard (messaging_bridge hooks).
    std::mutex s_cli_commit_mtx;
    // Issue #4728: number of threads blocked inside cli_body_lock_acquire()
    // right now (a genuine contender for the commit mutex). A cooperative
    // yield only has to wait for a takeover when somebody is actually
    // queued on the mutex; with the #4717 parallel bodies nobody is.
    std::atomic<std::size_t> s_cli_commit_waiters{0};
    // Issue #4716: the owning unique_lock is EXECUTION CONTEXT — the body
    // that holds the mutex parks on a fiber:join / channel wait and resumes
    // on another worker, and it must still find its own lock to unlock /
    // relock around the wait. A bare thread_local either lost the pointer
    // (UAF'd the #4054 way) or let a sibling fiber on the same worker unlock
    // a lock it does not own. It lives in the running fiber's context.
    std::unique_lock<std::mutex>*& s_tls_cli_body_lock() noexcept {
        return reinterpret_cast<std::unique_lock<std::mutex>*&>(
            aura::core::fiber_ctx::active().cli_body_lock);
    }
    // ── Issue #4699: cooperative-yield body-mutex handoff ─────────────
    //
    // The body mutex serializes the fiber bodies that share one Evaluator
    // (CLI thread backend + Soft Ready --serve-async denseness). It is
    // released across a WAIT (fiber:join, channel park, http-post) so a
    // sibling body can run while the waiter sleeps. A cooperative yield is
    // a wait too: without releasing the mutex across it, the sibling the
    // scheduler hands the worker to would block on the mutex forever (the
    // sibling runs on the SAME worker thread -> self-deadlock).
    //
    // The CLI thread backend has no scheduler that hands the worker over,
    // so the yielding body must WAIT until a sibling body has taken the
    // mutex over. Otherwise it re-acquires the mutex itself (barging) and
    // the bodies stay run-to-completion — the #4699 symptom. The takeover
    // is published as an epoch bump under s_cli_handoff_mtx; the yield
    // waits on the condition variable for the epoch to advance.
    //
    // The wait is skipped when no other body is alive (a single-fiber
    // program keeps the old no-op cost) and it is bounded, so a lost
    // wakeup can never hang a session.
    std::mutex s_cli_handoff_mtx;
    std::condition_variable s_cli_handoff_cv;
    std::uint64_t s_cli_handoff_epoch{0};
    // Pending fiber bodies (CLI thread backend + scheduler backend): a body
    // that was spawned and has not finished yet. The count is taken at SPAWN
    // time, not at body start: a sibling OS thread of the CLI thread backend
    // may not have started yet, and a yield that does not see it would hand
    // the turn over to nobody and run the body to completion.
    std::atomic<std::size_t> s_cli_body_pending{0};
    // #5066: --worker-threads N caps how many CLI fiber bodies run at once.
    // 0 means unlimited (one OS thread per fiber, the historical --load
    // default). The permit is taken for the whole body so a pure CPU loop
    // actually occupies one of the N workers.
    std::mutex s_cli_body_limit_mu;
    std::condition_variable s_cli_body_limit_cv;
    int s_cli_body_inflight = 0;
    // Issue #5919: reserve one live-thread slot for a thread-backend fiber
    // body. Admission is CAS-based so concurrent spawns cannot overshoot the
    // cap; the slot is released when the worker thread's lambda is destroyed.
    struct CliThreadFiberSlot {
        bool held = false;
        bool admitted = false;
        CliThreadFiberSlot() {
            const int max = s_cli_thread_fiber_max.load(std::memory_order_acquire);
            if (max <= 0) {
                admitted = true;
                return;
            }
            int live = s_cli_thread_fiber_live.load(std::memory_order_relaxed);
            while (live < max) {
                if (s_cli_thread_fiber_live.compare_exchange_weak(
                        live, live + 1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                    held = true;
                    admitted = true;
                    return;
                }
            }
        }
        ~CliThreadFiberSlot() {
            if (held)
                s_cli_thread_fiber_live.fetch_sub(1, std::memory_order_acq_rel);
        }
        CliThreadFiberSlot(const CliThreadFiberSlot&) = delete;
        CliThreadFiberSlot& operator=(const CliThreadFiberSlot&) = delete;
    };
    struct CliFiberBodyPermit {
        bool held = false;
        CliFiberBodyPermit() {
            const int limit = s_cli_body_limit.load(std::memory_order_acquire);
            if (limit <= 0)
                return;
            std::unique_lock<std::mutex> lock(s_cli_body_limit_mu);
            s_cli_body_limit_cv.wait(lock, [&] {
                return s_cli_body_inflight < s_cli_body_limit.load(std::memory_order_relaxed);
            });
            ++s_cli_body_inflight;
            held = true;
        }
        ~CliFiberBodyPermit() {
            if (!held)
                return;
            {
                std::lock_guard<std::mutex> lock(s_cli_body_limit_mu);
                --s_cli_body_inflight;
            }
            s_cli_body_limit_cv.notify_one();
        }
        CliFiberBodyPermit(const CliFiberBodyPermit&) = delete;
        CliFiberBodyPermit& operator=(const CliFiberBodyPermit&) = delete;
    };
    // Monotonic counter of SPAWNED bodies. The parent spawns its children
    // ONE AT A TIME, so a body that yields early can see "no sibling yet"
    // even though the parent is about to spawn the next one. Without this
    // counter the early body concludes that it is alone, skips the
    // hand-off and runs to completion - the run-to-completion symptom.
    // The counter tells the yielding body whether the sibling set changed
    // while it waited: if it did, a sibling exists and the body must keep
    // waiting for the hand-off instead of latching "solo".
    std::atomic<std::uint64_t> s_cli_spawn_epoch{0};
    // True while this thread runs a spawned fiber body (the CLI main / the
    // root program is not a body). Used by the yield hand-off to tell
    // "another body exists" (a body counts itself) from "a body exists".
    thread_local bool s_tls_in_fiber_body = false;
    // Sticky per-body flag: "this body waited for a hand-off and nothing
    // happened - no sibling took over and the parent spawned nobody else".
    // It keeps the yield a cheap no-op for a single-fiber program (the old
    // cost) instead of paying the bounded wait on every turn. It is
    // cleared as soon as a sibling is seen again.
    thread_local bool s_tls_cli_body_solo = false;
    // RAII: mark the end of a spawned fiber body (the pending count was
    // already taken by the spawn path).
    struct CliBodyDoneScope {
        CliBodyDoneScope() {
            s_tls_in_fiber_body = true;
            s_tls_cli_body_solo = false;
        }
        ~CliBodyDoneScope() {
            s_tls_in_fiber_body = false;
            s_cli_body_pending.fetch_sub(1, std::memory_order_acq_rel);
        }
        CliBodyDoneScope(const CliBodyDoneScope&) = delete;
        CliBodyDoneScope& operator=(const CliBodyDoneScope&) = delete;
        CliBodyDoneScope(CliBodyDoneScope&&) = delete;
        CliBodyDoneScope& operator=(CliBodyDoneScope&&) = delete;
    };
    // Publish that a body has taken the body mutex over (the epoch bump
    // wakes a yielding sibling that is waiting for its turn).
    void cli_body_lock_publish_takeover() {
        {
            std::scoped_lock<std::mutex> handoff_lock(s_cli_handoff_mtx);
            ++s_cli_handoff_epoch;
        }
        s_cli_handoff_cv.notify_all();
    }
    // Acquire the body mutex and publish the takeover so a yielding sibling
    // wakes up (the CLI thread backend has no scheduler to do the hand-off,
    // so the takeover publish IS the hand-off).
    void cli_body_lock_acquire(std::unique_lock<std::mutex>& lock) {
        // Issue #4728: publish that this acquire is CONTENDING before it
        // blocks, so a yielding body knows a takeover can actually land.
        s_cli_commit_waiters.fetch_add(1, std::memory_order_acq_rel);
        lock.lock();
        s_cli_commit_waiters.fetch_sub(1, std::memory_order_acq_rel);
        cli_body_lock_publish_takeover();
    }
    // Issue #4699: release the body mutex across a cooperative yield.
    //
    // wait_for_takeover is true in the CLI thread backend (no scheduler to
    // hand the worker over): the yielding body waits until a sibling body
    // has taken the mutex over, so the bodies interleave instead of
    // running to completion. In the scheduler backend the scheduler FIFO
    // (serve/worker.cpp) hands the worker to a sibling, so the yield only
    // releases the mutex and re-acquires it after the fiber resumes.
    struct CliBodyYieldHandoff {
        // Issue #4711: see CliBodyLockJoinGuard — M1 dropped across the
        // yield and re-taken after M0 (declared first = destroyed last).
        aura::messaging::EvalMutexWaitLockGuard eval_wait_lock;
        std::unique_lock<std::mutex>* lock = nullptr;
        bool released = false;
        explicit CliBodyYieldHandoff(bool wait_for_takeover) {
            if (!s_tls_cli_body_lock() || !s_tls_cli_body_lock()->owns_lock())
                return;
            lock = s_tls_cli_body_lock();
            // Another body can take the turn over. A body counts itself in
            // the pending registry, the CLI main / the root program does
            // not.
            const std::size_t pending = s_cli_body_pending.load(std::memory_order_acquire);
            const std::size_t others =
                s_tls_in_fiber_body ? (pending > 0 ? pending - 1 : 0) : pending;
            // A body CANNOT know whether the parent will spawn MORE
            // siblings: the parent spawns them one at a time, so "no
            // sibling yet" is not proof that there is none (the early body
            // would skip the hand-off and run to completion). A body
            // therefore waits once even when it looks alone, and latches
            // "solo" only if neither a hand-over nor a new spawn
            // happened - that keeps the yield a cheap no-op for a
            // single-fiber program.
            const bool sibling_alive =
                s_tls_in_fiber_body ? (others > 0 || !s_tls_cli_body_solo) : (others > 0);
            // Sample the takeover epoch BEFORE the unlock: the sibling that
            // takes the mutex over publishes its takeover after the unlock,
            // so the epoch must be read first or the takeover would be
            // missed and the yield would wait for the next one.
            std::uint64_t seen_epoch = 0;
            {
                std::scoped_lock<std::mutex> handoff_lock(s_cli_handoff_mtx);
                seen_epoch = s_cli_handoff_epoch;
            }
            // Sample the spawn epoch too: a spawn that lands while this
            // body waits means a sibling exists (or is about to run).
            const std::uint64_t seen_spawn = s_cli_spawn_epoch.load(std::memory_order_acquire);
            // Issue #4728: a takeover can only be published by a thread
            // that actually takes the commit mutex over. Since #4717 the
            // parallel fiber bodies never take it (they run on their own OS
            // threads), so the only possible publisher is the CLI main
            // thread itself — and it is the one yielding. Waiting for a
            // takeover that cannot come burned the full 200 ms deadline on
            // every root-program yield. Wait only when somebody is queued
            // on the mutex; otherwise this is the pre-#4699 release +
            // std::this_thread::yield() + re-acquire.
            const bool contender = s_cli_commit_waiters.load(std::memory_order_acquire) > 0;
            lock->unlock();
            // Clear the TLS slot while unlocked: a sibling body on this
            // OS thread must not observe our unlocked lock (#4054).
            s_tls_cli_body_lock() = nullptr;
            released = true;
            if (!wait_for_takeover || !sibling_alive || !contender) {
                // Issue #4728: hand the worker over explicitly when a
                // sibling exists but cannot take the mutex (parallel
                // bodies) — a cooperative yield still yields.
                if (sibling_alive)
                    std::this_thread::yield();
                return;
            }
            // Wait until a sibling body has taken the mutex over. Bounded:
            // a lost wakeup or a sibling that finished must never hang a
            // session - the yield then takes the mutex back.
            const auto deadline = std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(::aura::scale::kTwoHundred);
            std::unique_lock<std::mutex> handoff_lock(s_cli_handoff_mtx);
            while (s_cli_handoff_epoch == seen_epoch) {
                if (s_cli_body_pending.load(std::memory_order_acquire) == 0)
                    break; // no sibling body left to hand over to
                if (std::chrono::steady_clock::now() >= deadline)
                    break; // bounded: never hang a session
                s_cli_handoff_cv.wait_for(handoff_lock, std::chrono::milliseconds(5));
            }
            if (s_tls_in_fiber_body) {
                // Latch "solo" only when the body is provably alone: no
                // hand-over happened, the parent spawned nobody else while
                // we waited, and no other body is pending. A body that saw
                // a sibling (or a new spawn) keeps waiting for the
                // hand-off on its next turn.
                const bool handed_over = (s_cli_handoff_epoch != seen_epoch);
                const bool alone =
                    !handed_over &&
                    (s_cli_spawn_epoch.load(std::memory_order_acquire) == seen_spawn) &&
                    (s_cli_body_pending.load(std::memory_order_acquire) <= 1);
                s_tls_cli_body_solo = alone;
            }
        }
        ~CliBodyYieldHandoff() {
            if (!released || !lock)
                return;
            cli_body_lock_acquire(*lock);
            s_tls_cli_body_lock() = lock;
        }
        CliBodyYieldHandoff(const CliBodyYieldHandoff&) = delete;
        CliBodyYieldHandoff& operator=(const CliBodyYieldHandoff&) = delete;
        CliBodyYieldHandoff(CliBodyYieldHandoff&&) = delete;
        CliBodyYieldHandoff& operator=(CliBodyYieldHandoff&&) = delete;
    };
    // RAII: temporarily release denseness body mutex around wait/yield.
    //
    // Issue #4054: Soft Ready workers=1 runs denseness fibers as cooperative
    // fibers on ONE OS thread, so they share this thread_local. The old
    // TlsBodyLockScope prev-chain + unlock-without-clearing-TLS was wrong:
    // fiber A completing while sibling B was mid http-post/join wait restored
    // TLS to null (wiping B) or left a dangling pointer to A's destroyed
    // unique_lock. The next batch's fiber:join then UAF'd s_tls_cli_body_lock
    // (owns_lock on garbage) and Soft stopped answering stdin — classic
    // "first denseness MiniMax batch OK, second wedges session" (#4054).
    //
    // Protocol (mutex still serializes Evaluator touch; unlock only across wait):
    //   hold  → TLS points at our unique_lock
    //   wait  → unlock mutex AND clear TLS (sibling may install its own)
    //   resume→ re-lock mutex AND republish TLS
    //   end   → clear TLS only if it still points at us (never restore a
    //           yielded sibling's prev — that is the #4054 dangling chain)
    struct CliBodyLockJoinGuard {
        // Issue #4711: declared FIRST so it is destroyed LAST — the eval
        // mutex (M1) comes back AFTER the body mutex (M0) re-acquire in the
        // destructor body, keeping the single order M0 -> M1. Without this
        // the resume was M1 -> M0 against eval()'s M0 -> M1 (TSan
        // lock-order-inversion) and deadlocked against a fiber body that
        // holds M0 and enters eval (eval-current / JIT recompile).
        aura::messaging::EvalMutexWaitLockGuard eval_wait_lock;
        std::unique_lock<std::mutex>* lock = nullptr;
        bool unlocked = false;
        CliBodyLockJoinGuard() {
            if (s_tls_cli_body_lock() && s_tls_cli_body_lock()->owns_lock()) {
                lock = s_tls_cli_body_lock();
                lock->unlock();
                // Clear TLS while unlocked so a sibling denseness fiber on
                // this OS thread does not observe our unlocked lock.
                s_tls_cli_body_lock() = nullptr;
                unlocked = true;
            }
        }
        ~CliBodyLockJoinGuard() {
            if (unlocked && lock && !lock->owns_lock()) {
                // Issue #4699: tracked acquire - the takeover publish
                // wakes a yielding sibling that waits for its turn.
                cli_body_lock_acquire(*lock);
                s_tls_cli_body_lock() = lock;
            }
        }
        CliBodyLockJoinGuard(const CliBodyLockJoinGuard&) = delete;
        CliBodyLockJoinGuard& operator=(const CliBodyLockJoinGuard&) = delete;
        CliBodyLockJoinGuard(CliBodyLockJoinGuard&&) = delete;
        CliBodyLockJoinGuard& operator=(CliBodyLockJoinGuard&&) = delete;
    };
    // ── Issue #4700: fiber-cooperative channel waits ───────────────
    //
    // The channel send/recv primitives used to block the CALLING OS THREAD
    // on the channel condition_variable. Under --serve-async the caller is a
    // FIBER running on a worker thread, so the condvar wait froze the
    // whole worker: a peer fiber on the same worker (the sender) could
    // never run → deadlock (#4700).
    //
    // Cooperative protocol: a fiber that has to wait parks ITSELF
    // (FiberState::Waiting + Fiber::yield(BlockingIO)) and is woken by a
    // 1-byte write to its eventfd — the same wake protocol as fiber:join's
    // joiner wake (Scheduler::on_fiber_done) and MultiFiberMailbox's
    // notify_all_unlocked. The channel mutex is NEVER held across the
    // park (a parked fiber may be resumed on another worker thread).
    //
    // The waiter registry lives here (not in Evaluator::Channel) so the
    // evaluator module interface stays untouched: the channel address is
    // the registry key and the waiters are opaque Fiber pointers.
    // Issue #4700: a non-owning view of Evaluator::Channel. The Channel
    // type is private to the Evaluator, so the cooperative helpers take the
    // fields they need instead of the type — evaluator.ixx stays untouched.
    // Issue #4744: the payload a channel carries (see aura::compiler::ChannelMessage
    // in evaluator.ixx). A string keeps the #4714 copy-on-send shape; an
    // immediate value is the raw EvalValue word and needs no heap of the
    // sending body.
    //
    // Build the IMMEDIATE payload for one send. Returns false for a Ref value
    // (pair / closure / vector / hash / ...): its index names the SENDING
    // body's heap, so it cannot be delivered to another body.
    bool channel_message_from_immediate(const EvalValue& v, ChannelMessage& out) {
        // low2 == 01 is a Ref (pool-indexed heap type); every other encoding
        // is an immediate word (fixnum / #f / #t / void / symbol). Boxed floats
        // are pool-indexed too (#5993): they take the value-copy codec path.
        if ((v.val & 0x3) == 1 || is_float(v))
            return false;
        out.kind = ChannelMessage::Kind::kImmediate;
        out.raw = v.val;
        return true;
    }
    // Issue #4744: name the payload kind for the reject message, so a caller
    // that sent something undeliverable reads WHAT was rejected (the #4494
    // lesson: a silent drop turns a type mismatch into a deadlock).
    const char* channel_payload_kind_name(const EvalValue& v) {
        if (is_string(v))
            return "string";
        if (is_int(v))
            return "int";
        if (is_float(v))
            return "float";
        if (is_bool(v))
            return "bool";
        if (is_void(v))
            return "void";
        if (is_unspecified(v))
            return "unspecified";
        if (is_pair(v))
            return "pair";
        if (is_closure(v))
            return "closure";
        if (is_cell(v))
            return "cell";
        if (is_vector(v))
            return "vector";
        if (is_hash(v))
            return "hash";
        if (is_primitive(v))
            return "primitive";
        if (is_keyword(v))
            return "keyword";
        if (is_error(v))
            return "error";
        return "unknown";
    }
    // Issue #4744: turn one queued payload into a value of the RECEIVING body.
    // An immediate is already the value; a string is minted into this
    // evaluator's string heap (unchanged #4714 behaviour).
    // Template so this implementation unit never has to name the string-heap
    // type (it is not exported from the evaluator module; the call sites,
    // which do see it, instantiate here).
    template <typename Heap> EvalValue channel_message_to_value(Heap& heap, ChannelMessage&& msg) {
        if (msg.kind == ChannelMessage::Kind::kImmediate)
            return EvalValue{msg.raw};
        auto idx = heap.mint(std::move(msg.text));
        return make_string(static_cast<std::uint64_t>(idx));
    }
    struct ChannelView {
        const void* key = nullptr; // stable channel identity (the Channel address)
        std::mutex& mtx;
        std::condition_variable& cv;
        std::deque<ChannelMessage>& queue;
        std::size_t& buffer_size;
        std::size_t& waiting_receivers;
        bool& closed;
    };
    struct ChannelWaiter {
        aura::serve::Fiber* fiber = nullptr;
        bool sender = false; // true = parked sender, false = parked receiver
    };
    std::mutex s_channel_waiters_mtx;
    std::unordered_map<std::uint64_t, std::vector<ChannelWaiter>> s_channel_waiters;
    inline std::uint64_t channel_waiter_key(const void* ch) noexcept {
        return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(ch));
    }
    // Register the fiber as a waiter of the channel. The caller MUST hold
    // ch.mtx so a peer cannot slip between the predicate check and the
    // registration (the peer pushes under the same lock).
    void channel_register_waiter(const void* ch, aura::serve::Fiber* fiber, bool sender) {
        std::scoped_lock lk(s_channel_waiters_mtx);
        s_channel_waiters[channel_waiter_key(ch)].push_back(ChannelWaiter{fiber, sender});
    }
    // Drop the registration made by channel_register_waiter. Idempotent.
    void channel_unregister_waiter(const void* ch, aura::serve::Fiber* fiber, bool sender) {
        std::scoped_lock lk(s_channel_waiters_mtx);
        auto it = s_channel_waiters.find(channel_waiter_key(ch));
        if (it == s_channel_waiters.end())
            return;
        auto& vec = it->second;
        for (auto i = vec.begin(); i != vec.end(); ++i) {
            if (i->fiber == fiber && i->sender == sender) {
                vec.erase(i);
                break;
            }
        }
        if (vec.empty())
            s_channel_waiters.erase(it);
    }
    // Wake every parked waiter of the channel with the given role. Mirrors
    // MultiFiberMailbox::notify_all_unlocked: write the fiber's eventfd and
    // flip Waiting -> Ready so the scheduler may pick it up.
    void channel_wake_waiters(const void* ch, bool sender) {
        std::vector<aura::serve::Fiber*> to_wake;
        {
            std::scoped_lock lk(s_channel_waiters_mtx);
            auto it = s_channel_waiters.find(channel_waiter_key(ch));
            if (it == s_channel_waiters.end())
                return;
            auto& vec = it->second;
            for (auto i = vec.begin(); i != vec.end();) {
                if (i->sender == sender) {
                    to_wake.push_back(i->fiber);
                    i = vec.erase(i);
                } else {
                    ++i;
                }
            }
            if (vec.empty())
                s_channel_waiters.erase(it);
        }
        for (auto* f : to_wake) {
            if (!f || f->is_done())
                continue;
            // Publish Ready before writing the eventfd: the IO-thread watchdog
            // may probe the fd as soon as it is readable, and must see that
            // this wake was already converted into a runnable fiber.
            if (f->state() == aura::serve::FiberState::Waiting)
                f->set_state(aura::serve::FiberState::Ready);
            const int evfd = f->eventfd();
            if (evfd >= 0) {
                std::uint64_t one = 1;
                (void)::write(evfd, &one, sizeof(one));
            }
        }
    }
    // Issue #2554 / #3692: Fiber::yield is rejected while a mutation
    // boundary is live — the yield never swaps out, so parking would
    // hot-spin. Fall back to the host-thread wait in that case.
    bool channel_can_park_fiber() {
        if (aura_evaluator_mutation_boundary_depth() > 0)
            return false;
        if (aura::messaging::g_mutation_boundary_held &&
            aura::messaging::g_mutation_boundary_held())
            return false;
        return true;
    }
    // Park the calling fiber until it is woken. Returns true when the fiber
    // suspended, false when a wake was already pending (the caller must
    // re-check its predicate).
    bool channel_park_fiber(aura::serve::Fiber* fiber, int park_ms = 0,
                            const char* wait_kind = "chan-wait") {
        if (!fiber)
            return false;
        const int evfd = fiber->eventfd();
        if (evfd < 0)
            return false;
        // Issue #4700: a peer fiber on this worker may have written the wake
        // eventfd between our predicate check and the park. Consume it here
        // instead of parking on an already-signalled eventfd (which would
        // sleep forever).
        std::uint64_t primed = 0;
        if (::read(evfd, &primed, sizeof(primed)) == static_cast<ssize_t>(sizeof(primed)))
            return false; // wake already pending → caller re-checks
        // Issue #2554: park as Waiting BEFORE the yield;
        // Fiber::yield(BlockingIO) keeps the fiber off the worker queue
        // (unstealable) until the IO thread re-queues it after the wake.
        fiber->set_wait_kind(wait_kind, static_cast<std::uint64_t>(std::max(0, park_ms)));
        fiber->set_state(aura::serve::FiberState::Waiting);
        // Second drain after publishing Waiting: a producer that wrote the
        // eventfd before observing Waiting would otherwise leave the wake only
        // to the epoll re-arm path. Now any such wake is consumed here and the
        // caller re-checks its predicate instead of parking.
        if (::read(evfd, &primed, sizeof(primed)) == static_cast<ssize_t>(sizeof(primed))) {
            fiber->set_state(aura::serve::FiberState::Running);
            return false;
        }
        // Issue #5921: a timed channel wait parks with a deadline, so the
        // scheduler re-queues the fiber even when no sender arrives. This
        // keeps a long wait from pinning the worker while it polls.
        if (park_ms > 0)
            fiber->set_park_deadline_ms(park_ms);
        {
            // Issue #4700 / #2869: release the denseness body mutex across
            // the park. The parked fiber still owns that mutex, so a peer
            // fiber on the same worker would block on it forever (the same
            // protocol as the fiber:join wait).
            CliBodyLockJoinGuard body_lock_guard;
            aura::serve::Fiber::yield(aura::serve::YieldReason::BlockingIO);
        }
        if (park_ms > 0)
            fiber->clear_park_deadline();
        // Drain the eventfd so a stale wake cannot confuse the next park.
        std::uint64_t val = 0;
        while (::read(evfd, &val, sizeof(val)) > 0) {
        }
        fiber->set_state(aura::serve::FiberState::Running);
        return true;
    }
    // Issue #4700: cooperative (fiber) channel receive. Parks the calling
    // FIBER (never the worker thread) until a message is queued or the
    // channel is closed. Returns the message, or nullopt when the channel
    // was closed (the caller then returns the empty string).
    std::optional<ChannelMessage> channel_recv_cooperative(
        ChannelView& ch, aura::serve::Fiber* fiber, bool* cancelled_out = nullptr,
        std::optional<std::int64_t> timeout_ms = std::nullopt, bool* timed_out_out = nullptr) {
        ::aura::observability::SdtChannelWait sdt_wait;
        const void* key = ch.key;
        const auto deadline = timeout_ms ? std::optional(std::chrono::steady_clock::now() +
                                                         std::chrono::milliseconds(*timeout_ms))
                                         : std::nullopt;
        for (;;) {
            // Issue #4708: cancellation safepoint -- this is one of the
            // "blocking prims that already park", so a cancelled fiber must
            // leave the park loop instead of waiting for a message.
            if (fiber && fiber_cancel_take(static_cast<int64_t>(fiber->id()))) {
                if (cancelled_out)
                    *cancelled_out = true;
                return std::nullopt;
            }
            {
                std::unique_lock ul(ch.mtx);
                if (!ch.queue.empty()) {
                    auto msg = std::move(ch.queue.front());
                    ch.queue.pop_front();
                    aura_channel_note_queue_mutated(key);
                    ul.unlock();
                    // A parked sender may have buffer room again (buffered
                    // channel) — wake it so it can push.
                    channel_wake_waiters(key, /*sender=*/true);
                    ch.cv.notify_all();
                    return msg;
                }
                if (ch.closed) {
                    ul.unlock();
                    channel_wake_waiters(key, /*sender=*/true);
                    ch.cv.notify_all();
                    return std::nullopt;
                }
                // The queue/closed check comes first: a 0 ms timeout still
                // returns an already-queued message.
                if (deadline && std::chrono::steady_clock::now() >= *deadline) {
                    if (timed_out_out)
                        *timed_out_out = true;
                    ul.unlock();
                    return std::nullopt;
                }
                // Issue #2483: announce the waiting receiver so a rendezvous
                // send can proceed.
                ++ch.waiting_receivers;
                channel_register_waiter(key, fiber, /*sender=*/false);
                ul.unlock();
            }
            // We are a posted receiver: a parked sender (rendezvous) can
            // hand its message over now — wake it so it can push.
            channel_wake_waiters(key, /*sender=*/true);
            if (!channel_can_park_fiber()) {
                // The fiber cannot suspend (Fiber::yield is rejected while a
                // mutation boundary is live). Drop that hold first: waiting
                // on the channel while owning workspace_mtx_ deadlocks the
                // peer that needs the lock to produce the message (#5274).
                (void)aura_mutation_hold_release_before_block();
            }
            if (!channel_can_park_fiber()) {
                // Still held: the worker must host-wait (there is no safe
                // swapcontext under a real boundary). Keep the timeout and
                // the 50 ms cancellation cadence; an untimed wait here is
                // the #5921 whole-worker stall.
                TwPlainPark park_a; // Issue #5274: certified park across the wait
                std::unique_lock ul(ch.mtx);
                bool host_timed_out = false;
                while (!(ch.closed || !ch.queue.empty())) {
                    if (fiber_cancel_take(static_cast<int64_t>(fiber->id()))) {
                        if (cancelled_out)
                            *cancelled_out = true;
                        break;
                    }
                    auto wait_ms = std::chrono::milliseconds(::aura::scale::kFifty);
                    if (deadline) {
                        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                            *deadline - std::chrono::steady_clock::now());
                        if (left <= std::chrono::milliseconds::zero()) {
                            host_timed_out = true;
                            break;
                        }
                        wait_ms = std::min(wait_ms, left);
                    }
                    ch.cv.wait_for(ul, wait_ms);
                }
                --ch.waiting_receivers;
                channel_unregister_waiter(key, fiber, /*sender=*/false);
                if (host_timed_out) {
                    if (timed_out_out)
                        *timed_out_out = true;
                    ul.unlock();
                    ch.cv.notify_all();
                    return std::nullopt;
                }
                if (ch.queue.empty()) {
                    ul.unlock();
                    ch.cv.notify_all();
                    return std::nullopt;
                }
                auto msg = std::move(ch.queue.front());
                ch.queue.pop_front();
                aura_channel_note_queue_mutated(key);
                ul.unlock();
                ch.cv.notify_all();
                channel_wake_waiters(key, /*sender=*/true);
                return msg;
            }
            // Park the fiber — the worker thread stays free for peers.
            int park_ms = 0;
            if (deadline) {
                const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                    *deadline - std::chrono::steady_clock::now());
                park_ms = static_cast<int>(std::max<std::int64_t>(1, left.count()));
            }
            channel_park_fiber(fiber, park_ms, "chan-recv");
            {
                std::scoped_lock lk(ch.mtx);
                --ch.waiting_receivers;
            }
            channel_unregister_waiter(key, fiber, /*sender=*/false);
            // Re-check: the wake may have been spurious, or another
            // receiver may have taken the message.
        }
    }
    // Issue #4700: cooperative (fiber) channel send. Parks the calling FIBER
    // (never the worker thread) until the buffer has room (buffered
    // channel) or a receiver is posted (rendezvous).
    bool channel_send_cooperative(ChannelView& ch, ChannelMessage msg, aura::serve::Fiber* fiber,
                                  bool* cancelled_out = nullptr) {
        ::aura::observability::SdtChannelWait sdt_wait;
        const void* key = ch.key;
        for (;;) {
            // Issue #4708: cancellation safepoint (see
            // channel_recv_cooperative).
            if (fiber && fiber_cancel_take(static_cast<int64_t>(fiber->id()))) {
                if (cancelled_out)
                    *cancelled_out = true;
                return false;
            }
            {
                std::unique_lock ul(ch.mtx);
                if (ch.closed) {
                    ul.unlock();
                    return false;
                }
                // Issue #2483: buffer_size==0 must NOT short-circuit the wait
                // predicate (rendezvous waits for a posted receiver).
                const bool ready = ch.buffer_size > 0
                                       ? ch.queue.size() < ch.buffer_size
                                       : (ch.waiting_receivers > 0 && ch.queue.empty());
                if (ready) {
                    ch.queue.push_back(std::move(msg));
                    aura_channel_note_queue_mutated(key);
                    ul.unlock();
                    ch.cv.notify_all();
                    // A parked receiver can take the message now.
                    channel_wake_waiters(key, /*sender=*/false);
                    return true;
                }
                // No room yet — park as a sender.
                channel_register_waiter(key, fiber, /*sender=*/true);
                ul.unlock();
            }
            if (!channel_can_park_fiber()) {
                // Cannot suspend (live mutation boundary). Release the hold
                // before the host wait so the peer is not stuck on
                // workspace_mtx_ (#5274).
                (void)aura_mutation_hold_release_before_block();
                TwPlainPark park_a; // Issue #5274: certified park across the wait
                std::unique_lock ul(ch.mtx);
                ch.cv.wait(ul, [&]() {
                    if (ch.closed)
                        return true;
                    if (ch.buffer_size > 0)
                        return ch.queue.size() < ch.buffer_size;
                    return ch.waiting_receivers > 0 && ch.queue.empty();
                });
                channel_unregister_waiter(key, fiber, /*sender=*/true);
                if (ch.closed) {
                    ul.unlock();
                    return false;
                }
                ch.queue.push_back(std::move(msg));
                aura_channel_note_queue_mutated(key);
                ul.unlock();
                ch.cv.notify_all();
                channel_wake_waiters(key, /*sender=*/false);
                return true;
            }
            // Park the fiber — the worker thread stays free for peers.
            channel_park_fiber(fiber, 0, "chan-send");
            channel_unregister_waiter(key, fiber, /*sender=*/true);
            // Re-check the predicate (the wake may have been spurious).
        }
    }
    void denseness_body_unlock_hook(void** lock_out, bool* unlocked_out) {
        *lock_out = nullptr;
        *unlocked_out = false;
        if (s_tls_cli_body_lock() && s_tls_cli_body_lock()->owns_lock()) {
            *lock_out = s_tls_cli_body_lock();
            s_tls_cli_body_lock()->unlock();
            s_tls_cli_body_lock() = nullptr; // #4054: sibling-safe across yield
            *unlocked_out = true;
        }
    }
    void denseness_body_relock_hook(void* lock, bool unlocked) {
        if (unlocked && lock) {
            auto* l = static_cast<std::unique_lock<std::mutex>*>(lock);
            if (l && !l->owns_lock()) {
                // Issue #4699: tracked acquire (takeover publish).
                cli_body_lock_acquire(*l);
                s_tls_cli_body_lock() = l; // republish after wait
            }
        }
    }
    // Issue #5435: the commit lock serializes whole evals. A second eval
    // rebinds the workspace under the suspended one ("stale node id"), so a
    // session exec keeps the lock across its own (fiber:sleep). A session
    // fiber that then blocks in lock() pins the one Soft worker that can
    // wake the parked holder: a top-level sleep in one session hung every
    // other session's exec, and its own reply. A session fiber parks with a
    // short deadline instead and tries again: the worker stays free for the
    // holder.
    //
    // Only the serve-async session loops use this; they park at their top
    // level anyway. Fiber bodies keep the blocking acquire: parking them
    // multiplies deadline wakes, and every resume runs the evaluator's
    // resume-refresh on a worker while another one may be evaluating (the
    // chaos soak of test_mailbox_fiber_batch crashed with 64 fibers calling
    // eval concurrently).
    void cli_body_lock_acquire_parking_fiber(std::unique_lock<std::mutex>& lock) {
        // Issue #4176: read the fiber ONCE, before any yield. g_current_fiber
        // is thread_local and a park may resume the fiber on another worker.
        auto* self = aura::serve::g_current_fiber;
        if (self == nullptr || !channel_can_park_fiber()) {
            cli_body_lock_acquire(lock);
            return;
        }
        // Issue #4728: a contender is published for the whole wait, so a
        // yielding body knows a takeover can actually land.
        s_cli_commit_waiters.fetch_add(1, std::memory_order_acq_rel);
        auto pause = std::chrono::milliseconds(5);
        while (!lock.try_lock()) {
            self->set_wait_kind("cli-body-lock", static_cast<std::uint64_t>(pause.count()));
            self->set_state(aura::serve::FiberState::Waiting);
            self->set_park_deadline_ms(static_cast<int>(pause.count()));
            aura::serve::Fiber::yield(aura::serve::YieldReason::Explicit);
            self->clear_park_deadline();
            self->set_state(aura::serve::FiberState::Running);
            pause = std::min(pause * 2, std::chrono::milliseconds(::aura::scale::kFifty));
        }
        s_cli_commit_waiters.fetch_sub(1, std::memory_order_acq_rel);
        cli_body_lock_publish_takeover();
    }
    // Issue #4356: CLI main does not run inside complete_fiber, so it never
    // took s_cli_commit_mtx. read-line then pushed string_heap_
    // while a thread fiber mutated the same Evaluator. Acquire publishes
    // this unique_lock in the TLS slot the join / denseness wait hooks
    // already unlock. A thread that already holds the lock (the fiber
    // body, or an outer guard) gets nullptr and must not lock again.
    void* cli_main_body_lock_acquire_with(void (*acquire)(std::unique_lock<std::mutex>&)) {
        // Issue #4887/#4888: an offload worker evaluates a private service;
        // the parked submitting fiber holds s_cli_commit_mtx for its whole eval.
        if (aura::messaging::offload_private_eval_active())
            return nullptr;
        if (s_tls_cli_body_lock() && s_tls_cli_body_lock()->owns_lock())
            return nullptr;
        auto lk = std::make_unique<std::unique_lock<std::mutex>>(s_cli_commit_mtx, std::defer_lock);
        (*acquire)(*lk);
        s_tls_cli_body_lock() = lk.get();
        // The C hook hands ownership to cli_main_body_lock_release_impl.
        return lk.release();
    }
    void* cli_main_body_lock_acquire_impl() {
        // Issue #4699: tracked acquire (takeover publish).
        return cli_main_body_lock_acquire_with(&cli_body_lock_acquire);
    }
    // Issue #5435: the session-loop form, parked for on a session fiber.
    void* cli_main_body_lock_acquire_parking_impl() {
        return cli_main_body_lock_acquire_with(&cli_body_lock_acquire_parking_fiber);
    }
    void cli_main_body_lock_release_impl(void* p) {
        if (!p)
            return;
        const std::unique_ptr<std::unique_lock<std::mutex>> lk{
            static_cast<std::unique_lock<std::mutex>*>(p)};
        // #4054: clear TLS only when it still names this lock.
        if (s_tls_cli_body_lock() == lk.get())
            s_tls_cli_body_lock() = nullptr;
    }
    void wire_denseness_body_lock_hooks() {
        aura::messaging::g_denseness_body_unlock_for_wait = &denseness_body_unlock_hook;
        aura::messaging::g_denseness_body_relock_after_wait = &denseness_body_relock_hook;
        aura::messaging::g_cli_main_body_lock_acquire = &cli_main_body_lock_acquire_impl;
        aura::messaging::g_cli_main_body_lock_acquire_parking =
            &cli_main_body_lock_acquire_parking_impl;
        aura::messaging::g_cli_main_body_lock_release = &cli_main_body_lock_release_impl;
        // Issue #4722: name the thread-backend body to orch recv/reply
        // (#4061 reply gate) — scheduler fibers use g_current_fiber.
        aura::messaging::g_cli_body_fiber_id = &current_fiber_body_id;
        // Issue #5720: expose current fiber id to perf observability.
        aura::perf_obs::set_current_fiber_id_fn(+[]() noexcept -> std::uint64_t {
            const auto id = current_fiber_body_id();
            return id > 0 ? static_cast<std::uint64_t>(id) : 0;
        });
    }
} // namespace
// Issue #5033: inter-agent messaging registration parts. The
// registration is peeled by responsibility; the channel payload codec
// keeps its #4763 shape and is built once by messaging_channel_codec.
constexpr auto kChannelDatumKind4763 = static_cast<ChannelMessage::Kind>(2);
// Issue #4763: the structured-payload codec shared by the channel:send /
// channel:recv parts. The lambdas only name the evaluator, so the codec is
// rebuilt per registration and never outlives it.
struct MessagingChannelCodec {
    std::function<bool(const EvalValue&, std::string&, std::string&)> channel_encode;
    std::function<EvalValue(const std::string&)> channel_decode;
    std::function<EvalValue(ChannelMessage&&)> channel_recv_value;
};
MessagingChannelCodec RegSplitParts::messaging_channel_codec(Evaluator& ev) {
    // ── Issue #4763: structured channel payloads ─────────────────────────
    // A list / vector / hash payload (nested, with string and immediate
    // leaves) is DEEP-COPIED on channel:send: the sender serializes it into
    // a self-contained byte string (no heap index of the sending body
    // survives), and the receiver rebuilds a fresh value in its own heap. A
    // closure (or any other Ref with body-local state) is still rejected
    // loudly, at any depth. The datum kind rides in ChannelMessage::kind as
    // a value beyond kImmediate, local to this TU.
    //   'I' u64 raw | 'F' f64 bits | 'S' u64 n bytes | 'L' u64 n elems... tail
    //   'V' u64 n elems... | 'H' u64 n (key value)... | 'B' u64 n bytes (#5711)
    // A boxed float is a pool index, not an immediate double: copy its value
    // bits ('F'), never the sender's slot index (#5993).
    constexpr int kChannelDatumMaxDepth4763 = 256;
    constexpr std::size_t kChannelDatumMaxNodes4763 = 4'000'000;
    MessagingChannelCodec codec;
    codec.channel_encode = [&ev](const EvalValue& root, std::string& out,
                                 std::string& why) -> bool {
        auto vref = ev.primitives_.lookup("vector-ref");
        auto vlen = ev.primitives_.lookup("vector-length");
        std::size_t nodes = 0;
        auto put_u64 = [&out](std::uint64_t x) {
            char b[8];
            std::memcpy(b, &x, 8);
            out.append(b, 8);
        };
        auto pair_at = [&ev](const EvalValue& v, Pair& p) -> bool {
            std::scoped_lock slock(ev.alloc_storage_lock_);
            const auto idx = as_pair_idx(v);
            if (idx >= ev.pairs_.size())
                return false;
            p = ev.pairs_.load_slot(PairSlotId::from_size(idx));
            return true;
        };
        auto enc = [&](auto& self, const EvalValue& v, int depth) -> bool {
            if (++nodes > kChannelDatumMaxNodes4763 || depth > kChannelDatumMaxDepth4763) {
                why = "payload too large, too deep, or cyclic";
                return false;
            }
            if (is_string(v)) {
                const std::string text(ev.string_at(as_string_idx(v)));
                out.push_back('S');
                put_u64(text.size());
                out.append(text);
                return true;
            }
            if (is_float(v)) {
                // Issue #5993: a boxed float is a global-pool slot index. The
                // sender frame / fiber can die before channel:recv runs, so a
                // queued raw index is reclaimed and reused (5027.0 -> 15.0).
                // Copy the double value into the self-contained message.
                const double d = types::as_float(v);
                std::uint64_t bits = 0;
                std::memcpy(&bits, &d, sizeof(bits));
                out.push_back('F');
                put_u64(bits);
                return true;
            }
            if ((v.val & 0x3) != 1) { // immediate word
                out.push_back('I');
                put_u64(static_cast<std::uint64_t>(v.val));
                return true;
            }
            if (is_pair(v)) {
                std::vector<EvalValue> elems;
                EvalValue cur = v;
                while (is_pair(cur)) {
                    Pair p;
                    if (!pair_at(cur, p) || ++nodes > kChannelDatumMaxNodes4763) {
                        why = "payload too large, stale, or cyclic";
                        return false;
                    }
                    elems.push_back(p.car);
                    cur = p.cdr;
                }
                out.push_back('L');
                put_u64(elems.size());
                for (const auto& e : elems)
                    if (!self(self, e, depth + 1))
                        return false;
                return self(self, cur, depth + 1);
            }
            if (is_vector(v) && vref && vlen) {
                // Issue #6001 follow-up: snapshot the vector under the
                // allocation lock. A concurrent mint_vector can reallocate
                // vector_heap_ while this encode runs; unlocking vlen/vref
                // individually would also allow a torn length/element view.
                std::vector<EvalValue> elems;
                std::uint64_t n = 0;
                {
                    std::scoped_lock slock(ev.alloc_storage_lock_);
                    const EvalValue len = (*vlen)({v});
                    if (!is_int(len) || as_int(len) < 0) {
                        why = "vector";
                        return false;
                    }
                    n = static_cast<std::uint64_t>(as_int(len));
                    elems.reserve(n);
                    for (std::int64_t i = 0; i < as_int(len); ++i)
                        elems.push_back((*vref)({v, make_int(i)}));
                }
                out.push_back('V');
                put_u64(n);
                for (const auto& e : elems)
                    if (!self(self, e, depth + 1))
                        return false;
                return true;
            }
            if (is_hash(v)) {
                // Issue #5154: hash-keys built a fresh pair list in the
                // SENDER's heap on every send. That list was held only in
                // this C++ frame, so a concurrent file-heap sweep could
                // reclaim it mid-encode and the receiver rebuilt an EMPTY
                // hash (e.g. op=call lost). Copy the live slots straight
                // from the table, under the hash lock, instead: every entry
                // stays reachable through the rooted hash, so the encode
                // introduces no unrooted heap temporary at all.
                std::vector<std::pair<EvalValue, EvalValue>> entries;
                const std::uint64_t hidx = as_hash_idx(v);
                {
                    // Only the hash store is touched: the slots are copied
                    // into a C++ vector, no pair is minted, so the pairs
                    // lock the hash-keys path also takes is not needed.
                    std::scoped_lock hlock(ev.hash_tables_mutex());
                    if (hidx < g_hash_tables.size() && g_hash_tables[hidx] != nullptr &&
                        !aura_hash_gate_checked(hidx, ev.capability_tenant_id(),
                                                ev.effect_sandbox_mode(), "channel:send")) {
                        auto* ht = g_hash_tables[hidx];
                        const auto* meta = ht->metadata();
                        const auto* keys = ht->keys();
                        const auto* vals = ht->values();
                        for (std::size_t i = ht->capacity; i > 0; --i) {
                            if (!::aura::compiler::hash::hash_slot_is_live(meta[i - 1]))
                                continue;
                            entries.emplace_back(EvalValue{keys[i - 1]}, EvalValue{vals[i - 1]});
                        }
                    }
                }
                out.push_back('H');
                put_u64(entries.size());
                for (const auto& entry : entries)
                    if (!self(self, entry.first, depth + 1) || !self(self, entry.second, depth + 1))
                        return false;
                return true;
            }
            // Issue #5711: a bytes value (std/bytes, R7RS bytevector) is
            // copied by content; the receiver gets fresh bytes.
            if (std::string raw; types::is_opaque(v) && RegSplitParts::bytes_copy_out(ev, v, raw)) {
                out.push_back('B');
                put_u64(raw.size());
                out.append(raw);
                return true;
            }
            why = depth == 0
                      ? channel_payload_kind_name(v)
                      : std::string(channel_payload_kind_name(v)) + " nested in a list/vector/hash";
            return false;
        };
        return enc(enc, root, 0);
    };
    codec.channel_decode = [&ev](const std::string& in) -> EvalValue {
        // Issue #5294: every value this decode creates is rooted until the
        // TOP-LEVEL decode returns. The mints below charge the reclaim
        // window, so a mark can fire mid-build; without the roots it frees
        // the table/list the receiver is still filling (the caller then
        // reads an empty hash or a broken list). The frame spans the whole
        // decode, not one recursive node: a child value stays rooted while
        // its parent attaches it.
        // Issue #5928: every mint is published under CreationGuard before the
        // next sweep can see it, so this decode frame does not have to make
        // the process-wide collector stand down.
        codec_inflight_roots::ScopedFrame frame(codec_inflight_roots::FrameRooting::Registered);
        auto l2v = ev.primitives_.lookup("list->vector");
        auto mkhash = ev.primitives_.lookup("hash"); // (hash) = an empty table
        auto hset = ev.primitives_.lookup("hash-set!");
        std::size_t pos = 0;
        auto get_u64 = [&]() -> std::uint64_t {
            std::uint64_t x = 0;
            if (pos + 8 <= in.size())
                std::memcpy(&x, in.data() + pos, 8);
            pos += 8;
            return x;
        };
        auto cons = [&ev](const EvalValue& car, const EvalValue& cdr) -> EvalValue {
            std::scoped_lock slock(ev.alloc_storage_lock_);
            const auto pid = ev.pairs_.size();
            ev.pairs_.push_back({car, cdr});
            return make_pair(pid);
        };
        auto dec = [&](auto& self) -> EvalValue {
            if (pos >= in.size())
                return make_void();
            const char tag = in[pos++];
            switch (tag) {
                case 'I':
                    return EvalValue{static_cast<std::int64_t>(get_u64())};
                case 'F': {
                    const std::uint64_t bits = get_u64();
                    double d = 0.0;
                    std::memcpy(&d, &bits, sizeof(d));
                    codec_inflight_roots::CreationGuard guard;
                    const EvalValue fv = make_float(d);
                    codec_inflight_roots::push(frame.id(), fv.val);
                    return fv;
                }
                case 'S': {
                    const auto n = static_cast<std::size_t>(get_u64());
                    std::string text = in.substr(std::min(pos, in.size()), n);
                    pos += n;
                    codec_inflight_roots::CreationGuard guard;
                    const EvalValue text_value = make_string(
                        static_cast<std::uint64_t>(ev.string_heap_.mint(std::move(text))));
                    codec_inflight_roots::push(frame.id(), text_value.val);
                    return text_value;
                }
                case 'L': {
                    const auto n = static_cast<std::size_t>(get_u64());
                    std::vector<EvalValue> elems;
                    elems.reserve(std::min<std::size_t>(n, 1u << ::aura::scale::kBits16));
                    gc_roots::RootSpan elems_root;
                    for (std::size_t i = 0; i < n && pos < in.size(); ++i) {
                        elems.push_back(self(self));
                        elems_root.rebind(reinterpret_cast<const std::int64_t*>(elems.data()),
                                          elems.size());
                    }
                    gc_roots::Rooted<EvalValue> acc(self(self)); // tail
                    for (auto it = elems.rbegin(); it != elems.rend(); ++it) {
                        codec_inflight_roots::CreationGuard guard;
                        acc.set(cons(*it, acc.get()));
                        codec_inflight_roots::push(frame.id(), acc.raw());
                    }
                    return acc.get();
                }
                case 'V': {
                    const auto n = static_cast<std::size_t>(get_u64());
                    std::vector<EvalValue> elems;
                    gc_roots::RootSpan elems_root;
                    for (std::size_t i = 0; i < n && pos < in.size(); ++i) {
                        elems.push_back(self(self));
                        elems_root.rebind(reinterpret_cast<const std::int64_t*>(elems.data()),
                                          elems.size());
                    }
                    gc_roots::Rooted<EvalValue> acc(make_void()); // '() is void-terminated
                    for (auto it = elems.rbegin(); it != elems.rend(); ++it) {
                        codec_inflight_roots::CreationGuard guard;
                        acc.set(cons(*it, acc.get()));
                        codec_inflight_roots::push(frame.id(), acc.raw());
                    }
                    if (!l2v)
                        return acc.get();
                    codec_inflight_roots::CreationGuard guard;
                    const gc_roots::Rooted<EvalValue> vec((*l2v)({acc.get()}));
                    codec_inflight_roots::push(frame.id(), vec.raw());
                    return vec.get();
                }
                case 'B': {
                    const auto n = static_cast<std::size_t>(get_u64());
                    const std::size_t at = std::min(pos, in.size());
                    const std::size_t take = std::min(n, in.size() - at);
                    pos += n;
                    codec_inflight_roots::CreationGuard guard;
                    const EvalValue b = RegSplitParts::bytes_mint_copy(
                        ev, reinterpret_cast<const unsigned char*>(in.data() + at), take);
                    codec_inflight_roots::push(frame.id(), b.val);
                    return b;
                }
                case 'H': {
                    const auto n = static_cast<std::size_t>(get_u64());
                    codec_inflight_roots::CreationGuard guard;
                    const gc_roots::Rooted<EvalValue> h(mkhash ? (*mkhash)({}) : make_void());
                    codec_inflight_roots::push(frame.id(), h.raw());
                    codec_inflight_roots::push_hash_slot(frame.id(), as_hash_idx(h.get()));
                    for (std::size_t i = 0; i < n && pos < in.size(); ++i) {
                        const gc_roots::Rooted<EvalValue> k(self(self));
                        const gc_roots::Rooted<EvalValue> v(self(self));
                        if (hset)
                            (*hset)({h.get(), k.get(), v.get()});
                    }
                    return h.get();
                }
                default:
                    return make_void();
            }
        };
        {
            // Issue #5294: publish the whole frame while it is still alive,
            // so every value the decode built (inner hashes included) stays
            // rooted past the return; the frame covers the decode itself.
            const EvalValue result = dec(dec);
            codec_inflight_roots::publish_frame(frame.id());
            return result;
        }
    };
    const auto channel_decode = codec.channel_decode;
    codec.channel_recv_value = [&ev, channel_decode](ChannelMessage&& msg) -> EvalValue {
        if (msg.kind == kChannelDatumKind4763) {
            // Issue #5294: publish_frame already rooted every cons, string and
            // hash this payload names. publish_result would replace that set
            // with the outer value alone, and a sweep that sampled the heap
            // between the inner cons and the outer cons then wiped the inner
            // pair (the list arrived as (1 ())) or released the key string
            // (hash-ref of "tag" missed while hash-length stayed 1).
            return channel_decode(msg.text);
        }
        // Issue #6004: hold the codec registry lock across the mint and
        // publish_result so a concurrent sweep cannot sample the string
        // heap between them and reclaim the newly minted string.
        codec_inflight_roots::CreationGuard guard;
        const EvalValue recv_value = channel_message_to_value(ev.string_heap_, std::move(msg));
        codec_inflight_roots::publish_result(recv_value.val);
        return recv_value;
    };
    return codec;
}
void RegSplitParts::register_messaging_core_primitives(PrimRegistrar add, Evaluator& ev) {
    // ═══════════════════════════════════════════════════════════════
    // P14: Inter-Agent Messaging (P0)
    // ═══════════════════════════════════════════════════════════════
    // ── Messaging primitives ───────────────────────────────────
    //
    // send: global bridge (pushing to a target is session-independent)
    // recv: uses compiler_service_ + g_mailbox_read (per-service mailbox access)
    // my-id: uses compiler_service_ + g_session_id (per-service identity)
    // (send target-id message) → #t on success
    add("send", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.size() < 2 || !is_string(a[0]))
            return make_bool(false);
        auto& bridge = aura::messaging::g_messaging_bridge;
        if (!bridge.send)
            return make_bool(false);
        auto target = ev.string_at(as_string_idx(a[0]));
        // If message is already a string, send directly (backward compat, efficient).
        // Otherwise, JSON-encode it.
        std::string msg;
        if (is_string(a[1])) {
            msg = ev.string_at(as_string_idx(a[1]));
        } else {
            // Use json-encode primitive to serialize
            auto json_fn = ev.primitives_.lookup("json-encode");
            if (json_fn) {
                auto result = (*json_fn)({a[1]});
                if (is_string(result))
                    msg = ev.string_at(as_string_idx(result));
            }
        }
        if (msg.empty())
            return make_bool(false);
        return make_bool(bridge.send(target, msg));
    });
    // (broadcast message) — Send a message to ALL registered sessions (P2)
    // Uses g_session_list to enumerate sessions and bridge.send for each.
    // Returns number of messages sent (0 if no sessions or no service).
    add("broadcast", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty())
            return make_int(0);
        auto& bridge = aura::messaging::g_messaging_bridge;
        if (!bridge.send)
            return make_int(0);
        std::string msg;
        if (is_string(a[0])) {
            msg = ev.string_at(as_string_idx(a[0]));
        } else {
            auto json_fn = ev.primitives_.lookup("json-encode");
            if (json_fn) {
                auto result = (*json_fn)({a[0]});
                if (is_string(result))
                    msg = ev.string_at(as_string_idx(result));
            }
        }
        if (msg.empty())
            return make_int(0);
        // Enumerate sessions and send to each
        int sent = 0;
        if (aura::messaging::g_session_list && *aura::messaging::g_session_list) {
            auto names = (*aura::messaging::g_session_list)();
            for (auto& name : names) {
                if (bridge.send(name, msg))
                    ++sent;
            }
        }
        return make_int(sent);
    });
    // (recv [timeout-ms]) → message value
    //   Returns: message (string or parsed JSON value) on success,
    //            #<void> on timeout (distinguishable from #f = no service),
    //            #f if no messaging service available.
    //   Uses evaluator's stored ev.compiler_service_ (not global) for safety.
    //   Global g_current_compiler_service may dangle after service destruction.
    add("recv", [&ev](std::span<const EvalValue> a) -> EvalValue {
        auto svc = ev.compiler_service();
        if (!svc || !aura::messaging::g_mailbox_read)
            return make_bool(false);
        int timeout_ms = -1;
        if (a.size() >= 1 && is_int(a[0]))
            timeout_ms = static_cast<int>(as_int(a[0]));
        auto result = aura::messaging::g_mailbox_read(svc, timeout_ms);
        if (!result) {
            return make_bool(false);
        }
        auto& raw = *result;
        if (!raw.empty() && (raw[0] == '{' || raw[0] == '[' || raw[0] == '"')) {
            auto parse_fn = ev.primitives_.lookup("json-parse");
            if (parse_fn) {
                auto sid = ev.string_heap_.mint(raw);
                auto parsed = (*parse_fn)({make_string(sid)});
                if (!is_void(parsed))
                    return parsed;
            }
        }
        auto idx = ev.string_heap_.mint(std::move(*result));
        return make_string(idx);
    });
    // (my-id) → current session ID string
    add("my-id", [&ev](const auto&) -> EvalValue {
        auto svc = aura::messaging::g_current_compiler_service;
        if (!svc || !aura::messaging::g_session_id)
            return make_string(0);
        auto id = aura::messaging::g_session_id(svc);
        if (id.empty())
            id = "(unknown)";
        auto idx = ev.string_heap_.mint(id);
        return make_string(idx);
    });
    // (reply msg) → #t on success (sends to last message's sender)
    // Supports non-string values via JSON encoding.
    add("reply", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty())
            return make_bool(false);
        auto svc = aura::messaging::g_current_compiler_service;
        if (!svc || !aura::messaging::g_mailbox_last_sender)
            return make_bool(false);
        auto target = aura::messaging::g_mailbox_last_sender(svc);
        if (target.empty())
            return make_bool(false);
        auto& bridge = aura::messaging::g_messaging_bridge;
        if (!bridge.send)
            return make_bool(false);
        std::string msg;
        if (is_string(a[0])) {
            msg = ev.string_at(as_string_idx(a[0]));
        } else {
            auto json_fn = ev.primitives_.lookup("json-encode");
            if (json_fn) {
                auto result = (*json_fn)({a[0]});
                if (is_string(result))
                    msg = ev.string_at(as_string_idx(result));
            }
        }
        if (msg.empty())
            return make_bool(false);
        return make_bool(bridge.send(target, msg));
    });
    // (session-active? id) → #t if session exists
    add("session-active?", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty() || !is_string(a[0]) || !aura::messaging::g_session_exists)
            return make_bool(false);
        auto id = ev.string_at(as_string_idx(a[0]));
        return make_bool(aura::messaging::g_session_exists(id));
    });
    // (mailbox-count) → number of pending messages in our mailbox
    ObservabilityPrims::register_stats_impl("mailbox-count", [&ev](const auto&) -> EvalValue {
        auto svc = aura::messaging::g_current_compiler_service;
        if (!svc || !aura::messaging::g_mailbox_count)
            return make_int(0);
        return make_int(static_cast<std::int64_t>(aura::messaging::g_mailbox_count(svc)));
    });
}
// Issue #1585: the mailbox stats dashboard is one flat insert sequence; the
// phases below are the issue groups it appends, so no function exceeds the
// 300-line ceiling. Order is unchanged (helpers run in issue order).
namespace {
    // Issue #2511 / #2551: mailbox hold-exit drain + starvation fields.
    template <typename InsertKv> void mf_mailbox_hold_exit_fields(InsertKv& insert_kv) {
        using namespace aura::serve::mf_mailbox;
        // Issue #2511: outermost Guard exit forced deferred drain under budget.
        insert_kv("mailbox-hold-exit-drain-total",
                  static_cast<std::int64_t>(g_mf_mailbox_stats.mailbox_hold_exit_drain_total.load(
                      std::memory_order_relaxed)));
        insert_kv(
            "mailbox-hold-exit-drain-us-total",
            static_cast<std::int64_t>(g_mf_mailbox_stats.mailbox_hold_exit_drain_us_total.load(
                std::memory_order_relaxed)));
        insert_kv("mailbox-hold-exit-drain-us-max",
                  static_cast<std::int64_t>(g_mf_mailbox_stats.mailbox_hold_exit_drain_us_max.load(
                      std::memory_order_relaxed)));
        insert_kv(
            "mailbox-hold-exit-starvation-total",
            static_cast<std::int64_t>(g_mf_mailbox_stats.mailbox_hold_exit_starvation_total.load(
                std::memory_order_relaxed)));
        insert_kv("mailbox-hold-exit-force-resolved-total",
                  static_cast<std::int64_t>(
                      g_mf_mailbox_stats.mailbox_hold_exit_force_resolved_total.load(
                          std::memory_order_relaxed)));
        insert_kv("mailbox-hold-exit-drain-budget-us",
                  static_cast<std::int64_t>(mailbox_hold_drain_budget_us()));
        insert_kv("mailbox-hold-exit-drain-wired", 1);
        (insert_kv("schema-mutation-region-overlap-hard-reject-wired-v-read-compat-a",
                   ::aura::scale::kLiteralAD));
        (insert_kv("signature-marker-compat-j", ::aura::scale::kLiteralAD));
        // Issue #2551: production hard starvation + Agent throttle flag.
        insert_kv(
            "mailbox-hold-starvation-hard-total",
            static_cast<std::int64_t>(g_mf_mailbox_stats.mailbox_hold_starvation_hard_total.load(
                std::memory_order_relaxed)));
        insert_kv(
            "agent-throttle-for-mailbox-starvation",
            static_cast<std::int64_t>(g_mf_mailbox_stats.agent_throttle_for_mailbox_starvation.load(
                std::memory_order_relaxed)));
        insert_kv("mailbox-hold-starvation-hard-wired", 1);
        (insert_kv("schema-marker-compat-m", ::aura::scale::kLiteralBD));
        (insert_kv("signature-marker-compat-k", ::aura::scale::kLiteralBD));
    }
    // Issue #2680 / #2849 / #2903: shared-evaluator mid-mutation gate + wait histogram.
    template <typename InsertKv> void mf_mailbox_boundary_fields(InsertKv& insert_kv) {
        using namespace aura::serve::mf_mailbox;
        // Issue #2680 / #2849: shared-Evaluator mid-mutation delivery gate.
        // under_boundary_* are the Agent-facing #2849 names (same authority
        // as shared_evaluator_*). Production: hard-total under Strict /
        // production defaults; Soft: soft_observe. Always Backpressure —
        // never mid-mutation enqueue.
        insert_kv("mailbox-shared-evaluator-deferred-total",
                  static_cast<std::int64_t>(
                      g_mf_mailbox_stats.mailbox_shared_evaluator_deferred_total.load(
                          std::memory_order_relaxed)));
        insert_kv("mailbox-shared-evaluator-deferred-hard-total",
                  static_cast<std::int64_t>(
                      g_mf_mailbox_stats.mailbox_shared_evaluator_deferred_hard_total.load(
                          std::memory_order_relaxed)));
        insert_kv("mailbox-shared-evaluator-deferred-soft-observe-total",
                  static_cast<std::int64_t>(
                      g_mf_mailbox_stats.mailbox_shared_evaluator_deferred_soft_observe_total.load(
                          std::memory_order_relaxed)));
        insert_kv(
            "mailbox-under-boundary-deferred-total",
            static_cast<std::int64_t>(g_mf_mailbox_stats.mailbox_under_boundary_deferred_total.load(
                std::memory_order_relaxed)));
        insert_kv("mailbox-under-boundary-deferred-hard-total",
                  static_cast<std::int64_t>(
                      g_mf_mailbox_stats.mailbox_under_boundary_deferred_hard_total.load(
                          std::memory_order_relaxed)));
        insert_kv("mailbox-under-boundary-deferred-soft-observe-total",
                  static_cast<std::int64_t>(
                      g_mf_mailbox_stats.mailbox_under_boundary_deferred_soft_observe_total.load(
                          std::memory_order_relaxed)));
        insert_kv("mailbox-under-boundary-gate-wired", 1);
        (insert_kv("schema-mailbox-under-boundary-gate-wired-compat", ::aura::scale::kLiteralCD));
        (insert_kv("signature-mailbox-under-boundary-gate-wired-compat",
                   ::aura::scale::kLiteralCD));
        (insert_kv("schema-mailbox-under-boundary-gate-wired-compat-a", ::aura::scale::kLiteralDD));
        (insert_kv("signature-mailbox-under-boundary-gate-wired-compat-a",
                   ::aura::scale::kLiteralDD));
        // Issue #2903: deferred-under-boundary wait histogram + p50/p99/max.
        // Agents poll wait latency without stitching multiple queries.
        // Soft / zero-defer path: counters stay 0 (no hist noise).
        insert_kv(
            "mailbox-under-boundary-wait-us-total",
            static_cast<std::int64_t>(g_mf_mailbox_stats.mailbox_under_boundary_wait_us_total.load(
                std::memory_order_relaxed)));
        insert_kv(
            "mailbox-under-boundary-wait-samples",
            static_cast<std::int64_t>(g_mf_mailbox_stats.mailbox_under_boundary_wait_samples.load(
                std::memory_order_relaxed)));
        insert_kv(
            "mailbox-under-boundary-wait-us-max",
            static_cast<std::int64_t>(g_mf_mailbox_stats.mailbox_under_boundary_wait_us_max.load(
                std::memory_order_relaxed)));
        insert_kv(
            "mailbox-under-boundary-wait-us-p50",
            static_cast<std::int64_t>(g_mf_mailbox_stats.mailbox_under_boundary_wait_us_p50.load(
                std::memory_order_relaxed)));
        insert_kv(
            "mailbox-under-boundary-wait-us-p99",
            static_cast<std::int64_t>(g_mf_mailbox_stats.mailbox_under_boundary_wait_us_p99.load(
                std::memory_order_relaxed)));
        insert_kv("mailbox-under-boundary-wait-drop-total",
                  static_cast<std::int64_t>(
                      g_mf_mailbox_stats.mailbox_under_boundary_wait_drop_total.load(
                          std::memory_order_relaxed)));
        insert_kv(
            "mailbox-under-boundary-wait-hist-lt-100us",
            static_cast<std::int64_t>(g_mf_mailbox_stats.mailbox_under_boundary_wait_hist[0].load(
                std::memory_order_relaxed)));
        insert_kv(
            "mailbox-under-boundary-wait-hist-lt-1ms",
            static_cast<std::int64_t>(g_mf_mailbox_stats.mailbox_under_boundary_wait_hist[1].load(
                std::memory_order_relaxed)));
        insert_kv(
            "mailbox-under-boundary-wait-hist-lt-10ms",
            static_cast<std::int64_t>(g_mf_mailbox_stats.mailbox_under_boundary_wait_hist[2].load(
                std::memory_order_relaxed)));
        insert_kv(
            "mailbox-under-boundary-wait-hist-lt-100ms",
            static_cast<std::int64_t>(g_mf_mailbox_stats.mailbox_under_boundary_wait_hist[3].load(
                std::memory_order_relaxed)));
        insert_kv(
            "mailbox-under-boundary-wait-hist-ge-100ms",
            static_cast<std::int64_t>(g_mf_mailbox_stats.mailbox_under_boundary_wait_hist[4].load(
                std::memory_order_relaxed)));
        insert_kv("mailbox-under-boundary-wait-wired", 1);
        (insert_kv("schema-marker-compat-p", ::aura::scale::kLiteralED));
        (insert_kv("signature-marker-compat-o", ::aura::scale::kLiteralED));
    }
    // Issue #2958 / #3002 / #2987 / #3036 / #2587 / #2347 / #2972: SLO, delivery and mutation
    // fields.
    template <typename InsertKv> void mf_mailbox_slo_fields(InsertKv& insert_kv) {
        using namespace aura::serve::mf_mailbox;
        // Issue #2958: production hold-budget cancel on wait SLO breach.
        insert_kv(
            "mailbox-defer-slo-hold-cancel-total",
            static_cast<std::int64_t>(g_mf_mailbox_stats.mailbox_defer_slo_hold_cancel_total.load(
                std::memory_order_relaxed)));
        insert_kv(
            "mailbox-defer-slo-soft-observe-total",
            static_cast<std::int64_t>(g_mf_mailbox_stats.mailbox_defer_slo_soft_observe_total.load(
                std::memory_order_relaxed)));
        insert_kv("mailbox-defer-slo-breach-observe-total",
                  static_cast<std::int64_t>(
                      g_mf_mailbox_stats.mailbox_defer_slo_breach_observe_total.load(
                          std::memory_order_relaxed)));
        insert_kv(
            "mailbox-defer-slo-no-holder-total",
            static_cast<std::int64_t>(g_mf_mailbox_stats.mailbox_defer_slo_no_holder_total.load(
                std::memory_order_relaxed)));
        insert_kv(
            "mailbox-defer-slo-hold-cancel-wired",
            static_cast<std::int64_t>(g_mf_mailbox_stats.mailbox_defer_slo_hold_cancel_wired.load(
                std::memory_order_relaxed)));
        (insert_kv("schema-mailbox-defer-slo-hold-cancel-wired-compat", ::aura::scale::kLiteralFD));
        (insert_kv("signature-mailbox-defer-slo-hold-cancel-wired-compat",
                   ::aura::scale::kLiteralFD));
        // Issue #3002: SSOT live p99 sample feeds #2947 deny + #2958 cancel.
        insert_kv("mailbox-hold-slo-ssot-wired",
                  static_cast<std::int64_t>(g_mf_mailbox_stats.mailbox_hold_slo_ssot_wired.load(
                      std::memory_order_relaxed)));
        (insert_kv("schema-mailbox-hold-slo-ssot-wired-compat", ::aura::scale::kLiteralGD));
        (insert_kv("signature-mailbox-hold-slo-ssot-wired-compat", ::aura::scale::kLiteralGD));
        // Issue #2987: mailbox delivery residual hard-AND (steal table).
        insert_kv("mailbox-delivery-reject-layout-stamp-total",
                  static_cast<std::int64_t>(
                      g_mf_mailbox_stats.mailbox_delivery_reject_layout_stamp_total.load(
                          std::memory_order_relaxed)));
        insert_kv("mailbox-delivery-reject-ticket-stale-total",
                  static_cast<std::int64_t>(
                      g_mf_mailbox_stats.mailbox_delivery_reject_ticket_stale_total.load(
                          std::memory_order_relaxed)));
        insert_kv("mailbox-delivery-reject-residual-total",
                  static_cast<std::int64_t>(
                      g_mf_mailbox_stats.mailbox_delivery_reject_residual_total.load(
                          std::memory_order_relaxed)));
        insert_kv(
            "mailbox-delivery-reject-hard-total",
            static_cast<std::int64_t>(g_mf_mailbox_stats.mailbox_delivery_reject_hard_total.load(
                std::memory_order_relaxed)));
        insert_kv("mailbox-delivery-reject-soft-observe-total",
                  static_cast<std::int64_t>(
                      g_mf_mailbox_stats.mailbox_delivery_reject_soft_observe_total.load(
                          std::memory_order_relaxed)));
        insert_kv("mailbox-delivery-safety-wired",
                  static_cast<std::int64_t>(g_mf_mailbox_stats.mailbox_delivery_safety_wired.load(
                      std::memory_order_relaxed)));
        (insert_kv("schema-mailbox-delivery-safety-wired-compat", ::aura::scale::kLiteralHD));
        (insert_kv("signature-mailbox-delivery-safety-wired-compat", ::aura::scale::kLiteralHD));
        // Issue #3036: production residual RejectHard (no Soft escape).
        insert_kv(
            "mailbox-residual-hard-reject-total",
            static_cast<std::int64_t>(g_mf_mailbox_stats.mailbox_residual_hard_reject_total.load(
                std::memory_order_relaxed)));
        insert_kv(
            "mailbox-residual-hard-reject-wired",
            static_cast<std::int64_t>(g_mf_mailbox_stats.mailbox_residual_hard_reject_wired.load(
                std::memory_order_relaxed)));
        (insert_kv("schema-mailbox-residual-hard-reject-wired-compat", ::aura::scale::kLiteralID));
        (insert_kv("signature-mailbox-residual-hard-reject-wired-compat",
                   ::aura::scale::kLiteralID));
        // Issue #2587: mutate admission gate counter (hard reject
        // vs metric-only soft path; AC1 / AC2). Zero cost when
        // agent-throttle flag == 0 — single relaxed load at every
        // gate site (try_acquire + try_acquire_for_region +
        // public mutate prims + TransactionGuard host callback
        // transitively).
        insert_kv("mutate-rejected-mailbox-starvation-total",
                  static_cast<std::int64_t>(
                      g_mf_mailbox_stats.mutate_rejected_mailbox_starvation_total.load(
                          std::memory_order_relaxed)));
        insert_kv("mutate-rejected-mailbox-starvation-wired", 1);
        (insert_kv("schema-mutate-rejected-mailbox-starvation-wired-compat",
                   ::aura::scale::kLiteralJD));
        (insert_kv("signature-mutate-rejected-mailbox-starvation-wired-compat",
                   ::aura::scale::kLiteralJD));
        // Issue #2347: Strict hard audit + optional Guard-window force-rollback.
        // Soft path leaves hard-total / force-rollback-total at 0; Policy A
        // soft reject remains on recv-rejected-in-mutation-boundary.
        // Capacity 48 holds pre-#2347 keys + these additive rows without drop.
        const auto hard_tot = g_mf_mailbox_stats.recv_rejected_in_mutation_boundary_hard_total.load(
            std::memory_order_relaxed);
        const auto force_rb =
            g_mf_mailbox_stats.recv_boundary_force_rollback_total.load(std::memory_order_relaxed);
        insert_kv("recv-rejected-in-mutation-boundary-hard-total",
                  static_cast<std::int64_t>(hard_tot));
        insert_kv("recv_rejected_in_mutation_boundary_hard_total",
                  static_cast<std::int64_t>(hard_tot));
        insert_kv("recv-boundary-force-rollback-total", static_cast<std::int64_t>(force_rb));
        insert_kv("recv_boundary_force_rollback_total", static_cast<std::int64_t>(force_rb));
        insert_kv("mutate-mailbox-strict-wired", 1);
        insert_kv("recv-boundary-hard-wired", 1);
        (insert_kv("schema-schema-compat-t", ::aura::scale::kLiteralBC));
        (insert_kv("signature-recv-boundary-hard-wired-compat", ::aura::scale::kLiteralBC));
        // Issue #2972: per-mailbox inflight credit (additive).
        insert_kv("mailbox-credit-bp-total",
                  static_cast<std::int64_t>(
                      g_mf_mailbox_stats.mailbox_credit_bp_total.load(std::memory_order_relaxed)));
        insert_kv("mailbox-inflight-hwm",
                  static_cast<std::int64_t>(
                      g_mf_mailbox_stats.mailbox_inflight_hwm.load(std::memory_order_relaxed)));
        insert_kv("mailbox-credit-wired", 1);
        (insert_kv("schema-aura-serve-mf-mailbox-k-mailbox-credit-inflight",
                   kMailboxCreditInflightIssue));
        (insert_kv("signature-aura-serve-mf-mailbox-k-mailbox-credit-inflight",
                   kMailboxCreditInflightIssue));
    }
} // namespace
void RegSplitParts::register_messaging_mailbox_stats_primitive(Evaluator& ev) {
    // Issue #1585: process-global MultiFiberMailbox stats surface.
    // Full attach/broadcast/recv API is C++ (multi_fiber_mailbox.h);
    // agent frameworks bind via this dashboard + serve hooks.
    ObservabilityPrims::register_stats_impl(
        "query:mf-mailbox-stats", [&ev](const auto&) -> EvalValue {
            using namespace aura::serve::mf_mailbox;
            // Issue #1881: full health fields (priority / waits / linear).
            // Issue #2010: fanout-backpressure-rejects.
            // Issue #2188: recv-rejected-in-mutation-boundary.
            std::uint64_t pushes = 0, pops = 0, broadcasts = 0, bp = 0, attaches = 0, ph = 0,
                          waits = 0, tmo = 0, lchk = 0, lviol = 0, fbp = 0, rej_bound = 0,
                          def_mh = 0;
            MultiFiberMailbox::snapshot_global_full(pushes, pops, broadcasts, bp, attaches, ph,
                                                    waits, tmo, lchk, lviol, &fbp, &rej_bound,
                                                    &def_mh);
            // Capacity 64→128→256: #2188/#2312/#2347/#2378/#2987 + #2972 credit.
            auto* ht = FlatHashTable::create(::aura::scale::kTwoHundredFiftySix);
            if (!ht)
                return make_void();
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
            };
            insert_kv("pushes", static_cast<std::int64_t>(pushes));
            insert_kv("pops", static_cast<std::int64_t>(pops));
            insert_kv("broadcasts", static_cast<std::int64_t>(broadcasts));
            insert_kv("backpressure-rejects", static_cast<std::int64_t>(bp));
            insert_kv("fanout-backpressure-rejects", static_cast<std::int64_t>(fbp));
            insert_kv("attaches", static_cast<std::int64_t>(attaches));
            insert_kv("priority-high", static_cast<std::int64_t>(ph));
            insert_kv("recv-waits", static_cast<std::int64_t>(waits));
            insert_kv("recv-timeouts", static_cast<std::int64_t>(tmo));
            insert_kv("linear-checks", static_cast<std::int64_t>(lchk));
            insert_kv("linear-violations", static_cast<std::int64_t>(lviol));
            insert_kv("phase", static_cast<std::int64_t>(kMultiFiberMailboxPhase));
            insert_kv("schema", ::aura::scale::kLiteralKD);
            (insert_kv("schema-health-score-compat", ::aura::scale::kLiteralOC));
            (insert_kv("schema-mailbox-linear-violations-compat", ::aura::scale::kLiteralNC));
            // Issue #2188: forbid blocking recv under live MutationBoundary.
            insert_kv("recv-rejected-in-mutation-boundary", static_cast<std::int64_t>(rej_bound));
            insert_kv("recv-rejected-in-mutation-boundary-total",
                      static_cast<std::int64_t>(rej_bound));
            (insert_kv("schema-schema-compat-q", ::aura::scale::kLiteralAC));
            (insert_kv("signature-recv-rejected-in-mutation-boundary-total-compat",
                       ::aura::scale::kLiteralAC));
            insert_kv("recv-boundary-gate-wired", 1);
            insert_kv("health-wired", 1);
            // Issue #2312: push-side delivery gate — push / broadcast_fanout
            // defer (BP) when target fiber(s) hold MutationBoundary. Distinct
            // from recv-side recv-rejected-in-mutation-boundary (#2188); this
            // is the producer-side gate that prevents lock-order inversion vs
            // workspace_mtx_ + GcDeferReason::MutationHold under multi-agent
            // fanout. Reuses #2184 MutationSafetySnapshot + is_at_mutation_
            // boundary_safe truth table.
            insert_kv("mailbox-deferred-mutation-hold-total", static_cast<std::int64_t>(def_mh));
            insert_kv("mailbox_deferred_mutation_hold_total", static_cast<std::int64_t>(def_mh));
            insert_kv("mailbox-mutation-hold-gate-wired", 1);
            (insert_kv("schema-mutation-region-overlap-hard-reject-wired-compat",
                       ::aura::scale::kLiteralLD));
            (insert_kv("signature-mailbox-mutation-hold-gate-wired-compat",
                       ::aura::scale::kLiteralLD));
            // Issue #2378: defer drain SLA — depth / HWM / flush latency /
            // starvation (last-call + cumulative). Happy path depth=0 free.
            insert_kv("mailbox-deferred-depth",
                      static_cast<std::int64_t>(g_mf_mailbox_stats.mailbox_deferred_depth.load(
                          std::memory_order_relaxed)));
            insert_kv("mailbox_deferred_depth",
                      static_cast<std::int64_t>(g_mf_mailbox_stats.mailbox_deferred_depth.load(
                          std::memory_order_relaxed)));
            insert_kv(
                "mailbox-deferred-depth-high-water",
                static_cast<std::int64_t>(g_mf_mailbox_stats.mailbox_deferred_depth_high_water.load(
                    std::memory_order_relaxed)));
            insert_kv(
                "mailbox_deferred_depth_high_water",
                static_cast<std::int64_t>(g_mf_mailbox_stats.mailbox_deferred_depth_high_water.load(
                    std::memory_order_relaxed)));
            insert_kv("mailbox-deferred-flush-latency-us-total",
                      static_cast<std::int64_t>(
                          g_mf_mailbox_stats.mailbox_deferred_flush_latency_us_total.load(
                              std::memory_order_relaxed)));
            insert_kv(
                "mailbox-deferred-flush-samples",
                static_cast<std::int64_t>(g_mf_mailbox_stats.mailbox_deferred_flush_samples.load(
                    std::memory_order_relaxed)));
            insert_kv("mailbox-deferred-flush-latency-us-max",
                      static_cast<std::int64_t>(
                          g_mf_mailbox_stats.mailbox_deferred_flush_latency_us_max.load(
                              std::memory_order_relaxed)));
            insert_kv(
                "mailbox-defer-starvation-total",
                static_cast<std::int64_t>(g_mf_mailbox_stats.mailbox_defer_starvation_total.load(
                    std::memory_order_relaxed)));
            insert_kv(
                "mailbox_defer_starvation_total",
                static_cast<std::int64_t>(g_mf_mailbox_stats.mailbox_defer_starvation_total.load(
                    std::memory_order_relaxed)));
            insert_kv("mailbox-deferred-drain-opportunity-total",
                      static_cast<std::int64_t>(
                          g_mf_mailbox_stats.mailbox_deferred_drain_opportunity_total.load(
                              std::memory_order_relaxed)));
            insert_kv("mailbox-defer-drain-sla-wired", 1);
            (insert_kv("schema-mutation-region-overlap-hard-reject-wired-v-read-compat",
                       ::aura::scale::kLiteralMD));
            (insert_kv("signature-mailbox-defer-drain-sla-wired-compat",
                       ::aura::scale::kLiteralMD));
            mf_mailbox_hold_exit_fields(insert_kv);
            mf_mailbox_boundary_fields(insert_kv);
            mf_mailbox_slo_fields(insert_kv);
            return make_hash(ev.mint_hash_table(ht));
        });
}
void RegSplitParts::register_messaging_parallel_orch_stats_primitive(Evaluator& ev) {
    // Issue #1586 / #1881: process-global parallel_orch / parallel_intend stats.
    // Full spawn/join/aggregate API is C++ (parallel_orch.h); agent EDSL
    // surface for (parallel-intend ...) is #1587.
    ObservabilityPrims::register_stats_impl(
        "query:parallel-orch-stats", [&ev](const auto&) -> EvalValue {
            using namespace aura::serve::parallel_orch;
            std::uint64_t batches = 0, spawned = 0, joined = 0, ok = 0, err = 0, ff = 0, to = 0,
                          mb = 0, qr = 0, inv = 0, bok = 0, bpart = 0, jwait = 0, elapsed = 0,
                          retries = 0, circuit = 0;
            snapshot_global_ext(batches, spawned, joined, ok, err, ff, to, mb, qr, inv, bok, bpart,
                                jwait, elapsed, &retries, &circuit);
            // Capacity 48: pre-#2153 keys + join-drain residual/us/schema (#2153).
            auto* ht = FlatHashTable::create(query_hash_capacity_for(::aura::scale::kFortyEight));
            if (!ht)
                return make_void();
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            auto hcap = ht->capacity;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                for (const char* p = k_str; *p; ++p)
                    h = (h ^ static_cast<std::uint8_t>(*p)) * ::aura::compiler::stats::kFnvPrime;
                const auto fp = ::aura::compiler::hash::fingerprint(h);
                for (std::size_t at = 0; at < hcap; ++at) {
                    auto idx = ((h >> 1) + at) & (hcap - 1);
                    if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                        meta[idx] = fp;
                        auto kidx = ev.string_heap_.mint(k_str);
                        keys[idx] = make_string(static_cast<std::uint64_t>(kidx)).val;
                        vals[idx] = make_int(v).val;
                        ht->size++;
                        return;
                    }
                }
            };
            insert_kv("batches", static_cast<std::int64_t>(batches));
            insert_kv("spawned", static_cast<std::int64_t>(spawned));
            insert_kv("joined", static_cast<std::int64_t>(joined));
            insert_kv("ok", static_cast<std::int64_t>(ok));
            insert_kv("err", static_cast<std::int64_t>(err));
            insert_kv("fail-fast-aborts", static_cast<std::int64_t>(ff));
            insert_kv("timeouts", static_cast<std::int64_t>(to));
            insert_kv("mailbox-posts", static_cast<std::int64_t>(mb));
            // Issue #1881 health fields
            insert_kv("quota-rejects", static_cast<std::int64_t>(qr));
            insert_kv("invalid-batches", static_cast<std::int64_t>(inv));
            insert_kv("batch-ok", static_cast<std::int64_t>(bok));
            insert_kv("batch-partial", static_cast<std::int64_t>(bpart));
            insert_kv("join-wait-us-total", static_cast<std::int64_t>(jwait));
            insert_kv("avg-join-us", batches > 0 ? static_cast<std::int64_t>(jwait / batches) : 0);
            insert_kv("parallel-elapsed-us", static_cast<std::int64_t>(elapsed));
            // Issue #2007 FailurePolicy counters
            insert_kv("retries-performed", static_cast<std::int64_t>(retries));
            insert_kv("circuit-opened-total", static_cast<std::int64_t>(circuit));
            insert_kv("phase", static_cast<std::int64_t>(kParallelOrchPhase));
            insert_kv("schema", ::aura::scale::kLiteralND);
            (insert_kv("schema-health-score-compat", ::aura::scale::kLiteralOC));
            (insert_kv("schema-schema-compat-d", ::aura::scale::kLiteralXA));
            insert_kv("health-wired", 1);
            // Issue #2153: Timeout path secondary drain residual / wait.
            insert_kv(
                "join-drain-residual-total",
                static_cast<std::int64_t>(g_parallel_orch_stats.join_drain_residual_total.load(
                    std::memory_order_relaxed)));
            insert_kv("join-drain-us-total",
                      static_cast<std::int64_t>(g_parallel_orch_stats.join_drain_us_total.load(
                          std::memory_order_relaxed)));
            (insert_kv("schema-aura-orch-k-join-drain-timeout", ::aura::scale::kLiteralOD));
            (insert_kv("signature-aura-orch-k-join-drain-timeout", ::aura::scale::kLiteralOD));
            insert_kv("join-drain-wired", 1);
            return make_hash(ev.mint_hash_table(ht));
        });
}
void RegSplitParts::register_messaging_fiber_spawn_primitive(PrimRegistrar add, Evaluator& ev) {
    // (fiber:spawn fn) — Spawn a fiber (async).
    // fn is a 0-arg closure. Result retrievable via (fiber:join fid).
    //
    // Issue #2656 contract (CLI denseness / Hephaestus H9):
    //   Success → positive integer fiber id
    //   Failure → #f (or capability error object under sandbox)
    //   Never returns 0 or -1 on success.
    //
    // Backends:
    //   1. Scheduler — when g_fiber_spawn is set (serve-async /
    //      --serve-async-bench). Positive scheduler Fiber::id().
    //   2. Thread fallback — CLI stdin / denseness without serve-async.
    //      Joinable std::thread (registered + drained at ~Evaluator,
    //      Issue #3394) + positive high-bit ids (0x4000_0000 | seq).
    //      Pre-#2656 used negative ids starting at -1; denseness
    //      probes treated -1 as failure even though join worked.
    //
    // Concurrent denseness: thread fallback is a valid multi-worker
    // backend for axis-C rebind under load. Real stackful fibers need
    // serve-async / epoll. Sequential-yield fanout remains a supported
    // denseness surrogate when spawn is denied by capability/sandbox.
    add("fiber:spawn", [&ev](std::span<const EvalValue> a) -> EvalValue {
        // Issue #5714: write barrier — a spawned fiber's closure (and its
        // captured environment) can outlive the spawner's request arena.
        if (!a.empty() && (aura_gc_barrier_load() & kAuraGcBarrierArena) != 0 &&
            aura::req_arena::current_frame() != nullptr)
            ev.arena_promote_value(a[0], "fiber-spawn");
        if (a.empty() || !is_closure(a[0]))
            return make_bool(false);
        // Issue #1294 Phase 1: capability gate for fiber primitives.
        if (ev.sandbox_mode() && !ev.has_capability(aura::compiler::security::kCapFiber) &&
            !ev.has_capability(aura::compiler::security::kCapWildcard)) {
            ev.bump_capability_denial();
            return ev.make_refusal_error("capability denied: fiber required");
        }
        // Issue #5446: reclaim the threads of this Evaluator's finished
        // fibers; a fire-and-forget spawn is where nobody else would.
        reap_exited_thread_fibers(ev);
        auto cid = as_closure_id(a[0]);
        auto result_ptr = std::make_shared<std::optional<EvalValue>>();
        // Issue #1291 (P0): shared atomic holds the real fiber id.
        // Pre-#1291 captured `fid` by value at lambda creation (fid==0),
        // so workers wrote s_fiber_results[0] while joiners waited on
        // the real fid — hang forever. Shared state is published before
        // the worker runs complete_fiber.
        auto fid_holder = std::make_shared<std::atomic<int64_t>>(0);
        auto complete_fiber = [&ev, cid, result_ptr, fid_holder](bool* cli_body_active) {
            // Issue #4717 (P4): name the thread-backend body so an external
            // probe can tell a FIBER worker apart from any other task in the
            // process (the #4720 pin probe samples /proc/<pid>/task; under
            // TSan the sanitizer's own runtime thread used to be miscounted
            // as a fiber, making AC13 read 3 workers instead of 2).
            ::pthread_setname_np(::pthread_self(), "aura-fiber");
            // Issue #2738: when using CLI std::thread backend, serialize body
            // evaluation against other thread-fibers on this process. Scheduler
            // path (g_fiber_spawn) does not take this lock — fibers are isolated.
            // Detect thread-backend after spawn by checking g_fiber_spawn absence
            // at run time would be racy; instead lock only when the launch path
            // sets the "thread" fid bit (see below). Here: always take the mutex
            // when g_fiber_spawn is null at body start (CLI denseness).
            //
            // Issue #2869: publish TLS lock pointer so nested fiber:join can
            // temporarily unlock while waiting for a child (child needs this
            // mutex to run on the thread backend).
            // Issue #4699: the pending-body count was taken by the spawn
            // path (before this body existed); this scope only marks the
            // end of the body so a cooperative yield knows that no sibling
            // body is left to hand the turn over to.
            // Issue #4708: publish this body's fiber id so a cancellation
            // safepoint can find it on the thread backend (scheduler fibers
            // answer through aura::serve::g_current_fiber instead).
            struct FiberBodyIdScope {
                std::int64_t prev;
                explicit FiberBodyIdScope(std::int64_t id) noexcept
                    : prev(s_tls_fiber_body_id) {
                    s_tls_fiber_body_id = id;
                }
                ~FiberBodyIdScope() noexcept { s_tls_fiber_body_id = prev; }
                FiberBodyIdScope(const FiberBodyIdScope&) = delete;
                FiberBodyIdScope& operator=(const FiberBodyIdScope&) = delete;
                FiberBodyIdScope(FiberBodyIdScope&&) = delete;
                FiberBodyIdScope& operator=(FiberBodyIdScope&&) = delete;
            } body_id_scope(fid_holder->load(std::memory_order_acquire));
            CliBodyDoneScope body_done_scope;
            // Issue #4717 (P4 keystone of #4707): the fiber body NO LONGER
            // takes s_cli_commit_mtx (it was the whole-body mutex). The
            // whole-body serialization is gone: two bodies on the thread
            // backend run concurrently. Everything they used to rely on the
            // outer lock for is now either per-body (fiber Context: self-TCO
            // stamp, eval depth, file-diag root) or has its own guard
            // (env_frames_ 16-way shards, alloc_storage_lock_, workspace_mtx_,
            // s_fiber_results_mtx). The mutex survives as the NARROW commit
            // lock the CLI main thread takes around a top-level form
            // (cli_main_body_lock_acquire_impl); a body never touches it, so
            // the wait/join handoff helpers below become no-ops on the body
            // path (s_tls_cli_body_lock() stays null).
            // Issue #5761 (L1 step 1): the body runs in a fiber-private frame.
            // What it allocates and never lets escape is handed back as one
            // block when the body returns, without a shared mark. The #5714 /
            // #5729 objection to one whole-body request arena (a long-lived
            // event loop's garbage must still be reclaimed while it runs) is
            // met by graduation: once the frame has tagged
            // kFiberPrivateGraduateObjs objects, the next safepoint turns them
            // into shared-heap objects for the periodic GC, so at most one
            // window is ever held out of it. AURA_FIBER_PRIVATE_HEAP=0 runs
            // the body in the shared heap as before.
            {
                struct FiberPrivateHeapScope {
                    Evaluator& ev;
                    aura::req_arena::RequestArenaFrame* frame;
                    std::optional<EvalValue>& out;
                    FiberPrivateHeapScope(Evaluator& e, aura::req_arena::RequestArenaFrame* f,
                                          std::optional<EvalValue>& o) noexcept
                        : ev(e)
                        , frame(f)
                        , out(o) {}
                    ~FiberPrivateHeapScope() {
                        if (frame == nullptr)
                            return;
                        // The result escapes to every joiner: promote it, then
                        // release everything else the body left in the frame.
                        const EvalValue r = out.has_value() ? *out : make_void();
                        (void)ev.exit_request_arena(frame, r);
                    }
                    FiberPrivateHeapScope(const FiberPrivateHeapScope&) = delete;
                    FiberPrivateHeapScope& operator=(const FiberPrivateHeapScope&) = delete;
                    FiberPrivateHeapScope(FiberPrivateHeapScope&&) = delete;
                    FiberPrivateHeapScope& operator=(FiberPrivateHeapScope&&) = delete;
                } private_heap(ev, ev.enter_fiber_private_heap(), *result_ptr);
                *result_ptr = ev.apply_closure(cid, {});
            }
            // Issue #4699: publish the body end so a sibling body that is
            // waiting for its turn (a cooperative yield) does not stall on
            // a takeover that will never come.
            cli_body_lock_publish_takeover();
            bool result_published = false;
            bool result_sealed = false;
            // Issue #1291: wait until spawn path publishes the real fid
            // AND registers s_fiber_results[fid] (g_fiber_spawn may run
            // the body before returning / before register).
            bool arena_published = false;
            for (int spin = 0; spin < ::aura::scale::kLiteralPD; ++spin) {
                const int64_t fid = fid_holder->load(std::memory_order_acquire);
                if (fid != 0 && !arena_published) {
                    // Issue #4714: copy-on-send. Promote the fiber's
                    // private string nursery into shared old space (one
                    // narrow lock) BEFORE the result is marked ready, so
                    // no joiner can observe a nursery-owned value.
                    // Deliberately outside s_fiber_results_mtx: the #4710
                    // result-root provider takes that mutex while the
                    // reclaim holds alloc_storage_lock_, and promoting
                    // under it would invert that order.
                    (void)ev.publish_fiber_string_arena(static_cast<std::uint64_t>(fid));
                    // Issue #4714 Row 2: the production slab needs no copy —
                    // its payloads already name shared slots. Close the batch
                    // (return the unused tail, one narrow lock) and fence so
                    // a joiner observes this fiber's string bytes. Also
                    // outside s_fiber_results_mtx, for the same lock-order
                    // reason as the copy-on-send publish above.
                    (void)ev.publish_fiber_slab(static_cast<std::uint64_t>(fid));
                    arena_published = true;
                }
                if (fid != 0) {
                    // Issue #5190: a finished fiber's result is shared with
                    // every joiner. Hashes in it are no longer local. Once,
                    // not on every spin.
                    if (!result_sealed && result_ptr && result_ptr->has_value()) {
                        ev.seal_workspace_value(**result_ptr);
                        result_sealed = true;
                    }
                    // Drop the CLI body-liveness count before publishing ready
                    // so a woken joiner or sibling body calling
                    // reclaim_tw_fiber_exit_slices() immediately sees this body
                    // as exited (keeps #4710/#4714 lock order: no mutex held).
                    if (cli_body_active != nullptr && *cli_body_active) {
                        *cli_body_active = false;
                        aura_fiber_body_exit();
                    }
                    std::scoped_lock<std::mutex> lock(s_fiber_results_mtx);
                    auto it = s_fiber_results.find(fid);
                    if (it != s_fiber_results.end()) {
                        it->second.ready = true;
                        s_fiber_results_cv.notify_all();
                        result_published = true;
                        break;
                    }
                }
                std::this_thread::yield();
            }
            // Best-effort notify even if registration raced past timeout.
            if (!result_published)
                s_fiber_results_cv.notify_all();
            // Issue #5099 / #5100: this body has returned, so its capture
            // frames are dead except the still-pinned body closure. When no
            // other body is inside the walker, reclaim now — a batch's frames
            // otherwise stay allocated until a later full-heap pass, and each
            // pass recounted the whole dead set.
            // Issue #5294: a channel decode on the receiver's body may hold
            // a value only in a C++ frame right now (it registers itself in
            // codec_inflight_roots, but a mint can land between the mint and
            // that registration). Do not start a mark from a body exit while
            // a decode is in flight anywhere in the process - the next
            // allocation outside the decode runs it.
            if (result_published && aura_fiber_bodies_running_other() == 0 &&
                aura_fiber_spawn_starting() == 0 && !codec_inflight_roots::collection_blocked()) {
                if (aura::serve::g_current_fiber != nullptr) {
                    // Issue #5739: under the M:N scheduler, never force a full
                    // STW reclaim on every fiber exit (which turns 10k fiber
                    // drains into 10k full STWs). Signal pending GC work and
                    // let the pacer + cooperative worker yield/idle slices
                    // reclaim incrementally.
                    aura_gc_set_scheduler_work_pending(true);
                    ev.maybe_reclaim_tw_unreachable();
                } else {
                    // Issue #5099/#5920: the CLI thread backend must not take
                    // a full STW here. A blocked waiter (join/sleep/accept)
                    // owns the collector through bounded slices; between its
                    // park slices it is unparked, so the old full mark
                    // bypassed the slice budget (tw_reclaim events, 8-70 ms
                    // pauses). Advance slices instead.
                    (void)ev.reclaim_tw_fiber_exit_slices();
                }
            }
        };
        // Issue #4842: a fiber:spawn body started from inside an orch agent
        // body inherits the agent-apply waiver. The parent body holds the
        // per-Evaluator gate for its whole lifetime, so a nested scope /
        // agent spawn from this body must not queue on that gate -- it
        // could only start after the parent's join returned, and the
        // parent's inner scope-join-all always timed out. The flag lives
        // in the per-execution Context (below), so it follows a scheduler
        // fiber across a steal as well as a thread-backend body.
        const bool inherited_body_ctx =
            Evaluator::agent_apply_hold_depth() > 0 ||
            (aura::serve::g_current_fiber != nullptr &&
             aura::serve::g_current_fiber->orch_agent_boundary_active()) ||
            ev.eval_ctx().orch_body_inherited;
        auto run_body_impl = [&ev, inherited_body_ctx, complete_fiber](bool* cli_body_active) {
            auto& ctx = ev.eval_ctx();
            const bool prev = ctx.orch_body_inherited;
            ctx.orch_body_inherited = prev || inherited_body_ctx;
            struct RestoreInherited : ::aura::core::NoCopy {
                aura::core::fiber_ctx::Context& ctx;
                bool prev;
                ~RestoreInherited() { ctx.orch_body_inherited = prev; }
            } restore{{}, ctx, prev};
            complete_fiber(cli_body_active);
        };
        auto run_body = [run_body_impl]() { run_body_impl(nullptr); };
        int64_t fid = 0;
        // Issue #4699: the pending-body count is taken at SPAWN time, before
        // the body exists: a sibling body of the CLI thread backend may not
        // have started yet, and a cooperative yield that does not see it
        // would hand the turn over to nobody and run the body to
        // completion. The body scope drops the count when the body ends.
        s_cli_body_pending.fetch_add(1, std::memory_order_acq_rel);
        // Issue #4699: the spawn epoch tells a yielding sibling that the
        // parent spawned another body (the parent spawns one at a time, so
        // the sibling set grows while the sibling waits for its turn).
        s_cli_spawn_epoch.fetch_add(1, std::memory_order_acq_rel);
        // In serve-async mode: use g_fiber_spawn to create a real fiber
        if (aura::messaging::g_fiber_spawn) {
            // Issue #4176: at RLIMIT_NOFILE exhaustion the Fiber ctor
            // throws std::system_error ("fiber eventfd"). Swallow it and
            // fail per the #2656 contract (#f) instead of unwinding
            // through the fiber trampoline (kills the session fiber →
            // permanent sock stall). A failing scheduler must NOT fall
            // through to the thread backend either — spawn_failed skips
            // the fallback so the caller sees an honest failure.
            bool spawn_failed = false;
            try {
                // Issue #5099: the scheduler pin must name THIS closure, not
                // every closure allocated before the spawn.
                aura_fiber_note_spawn_body(static_cast<std::uint64_t>(cid));
                fid = aura::messaging::g_fiber_spawn(run_body);
                if (fid <= 0)
                    spawn_failed = true;
            } catch (const std::exception&) {
                fid = 0;
                spawn_failed = true;
            }
            fid_holder->store(fid, std::memory_order_release);
            if (spawn_failed) {
                // No body will run: drop the pending-body count.
                s_cli_body_pending.fetch_sub(1, std::memory_order_acq_rel);
                return make_bool(false);
            }
        }
        // Fallback (CLI denseness / stdin): std::thread with positive ids.
        if (fid <= 0) {
            // Issue #5919: reserve a live-thread slot before any bookkeeping.
            // At the cap fiber:spawn answers #f (the #2656 failure contract)
            // so a webhook / websocket accept loop refuses the connection
            // instead of creating another OS thread.
            auto thread_slot = std::make_shared<CliThreadFiberSlot>();
            if (!thread_slot->admitted) {
                s_cli_body_pending.fetch_sub(1, std::memory_order_acq_rel);
                return make_bool(false);
            }
            // Issue #2656: positive thread-fallback ids. High bit set so
            // they never collide with low scheduler Fiber::id() values
            // and never equal -1 (denseness failure sentinel).
            static std::atomic<std::int64_t> thread_fiber_seq{0};
            const auto seq = thread_fiber_seq.fetch_add(1, std::memory_order_relaxed) + 1;
            fid = static_cast<std::int64_t>(::aura::scale::kThreadFiberIdBase) | seq;
            fid_holder->store(fid, std::memory_order_release);
            // Issue #4697: root the pending body closure BEFORE the worker
            // thread starts. The body closure is a tree-walker temporary
            // that this spawn drops on return, so the tree-walker reclaim
            // (the #4459 / #4474 safepoint) could erase it before the
            // worker applied it: apply_closure returned nullopt, the body
            // never ran and fiber:join returned void (silent result loss).
            aura_fiber_root_pending_body(static_cast<void*>(&ev), static_cast<std::uint64_t>(cid),
                                         static_cast<std::uint64_t>(fid));
            {
                std::scoped_lock<std::mutex> lock(s_fiber_results_mtx);
                s_fiber_results[fid] = FiberResult{result_ptr, false};
            }
            // Issue #3394: joinable (NOT detached). Registered so
            // fiber:join and ~Evaluator (Evaluator::drain_thread_fibers)
            // can join the worker before the Evaluator's workspace/arena
            // goes away.
            {
                // Issue #4758: the new thread mallocs before aura_fiber_body_enter.
                // Publish that window first and wait out a sweep that already
                // holds the gate, then hand the drop to the child (after body
                // enter) or back to this catch if the thread never starts.
                auto spawn_slot = std::make_shared<std::atomic<int>>(0);
                auto end_spawn_starting = [spawn_slot]() noexcept {
                    if (spawn_slot->exchange(1, std::memory_order_acq_rel) == 0)
                        aura_fiber_spawn_starting_end();
                };
                aura_fiber_spawn_starting_begin();
                // Issue #5907: from the first CLI thread-fiber on, Moving compact
                // is unsafe in this process (see moving_densify_health.hh).
                aura::core::moving_densify_health::g_cli_thread_fiber_force_no_moving.store(
                    1, std::memory_order_relaxed);
                // Issue #5907: the sticky flag is the shared, module-level
                // equivalent read by Arena::moving_compact_enabled(). A
                // Moving window published by one CLI fiber is process-wide
                // and can be left red by another fiber's apply; once the
                // thread backend spawns a fiber, correctness wins over the
                // Moving compaction optimization.
                aura::ast::arm_moving_incomplete_remap_sticky();
                ev.arm_cli_spawn_gate();
                try {
                    std::scoped_lock<std::mutex> lock(s_thread_fiber_threads_mtx);
                    // Issue #4768: the CLI std::thread backend is the one body
                    // class with NO certified tree-walker segment (the serve
                    // backend's Fiber attaches one on resume, so its frames are
                    // visible to the sweep registry). Mark this body live for its
                    // whole lifetime: a file-heap sweep that starts while it runs
                    // either sees this counter and stands down, or this body sees
                    // the sweep gate and waits (see aura_fiber_body_enter).
                    s_thread_fiber_threads.emplace(
                        fid, std::make_pair(
                                 static_cast<const void*>(&ev),
                                 std::thread([run_body_impl, owner = static_cast<const void*>(&ev),
                                              fid, end_spawn_starting, thread_slot]() {
                                     // Body enter first, then drop the startup count,
                                     // so the two stand-down inputs overlap.
                                     aura_fiber_body_enter();
                                     end_spawn_starting();
                                     CliFiberBodyPermit permit;
                                     bool cli_body_active = true;
                                     struct CliFiberBodyGuard : ::aura::core::NoCopy {
                                         bool& active;
                                         ~CliFiberBodyGuard() {
                                             if (active) {
                                                 active = false;
                                                 aura_fiber_body_exit();
                                             }
                                         }
                                     } body_guard{{}, cli_body_active};
                                     run_body_impl(&cli_body_active);
                                     if (cli_body_active) {
                                         cli_body_active = false;
                                         aura_fiber_body_exit();
                                     }
                                     // Issue #5446: the body is gone. Name this fiber so
                                     // its thread is joined without a fiber:join.
                                     note_thread_fiber_exited(owner, fid);
                                     (void)permit;
                                 })));
                } catch (...) {
                    // [SILENCE-PRIM-#4758] std::thread can throw after the
                    // spawn-starting count is published. Drop it and rethrow
                    // so a thread that never starts does not hold the sweep gate.
                    ev.release_cli_spawn_gate_on_owner_thread();
                    end_spawn_starting();
                    throw;
                }
            }
            return make_int(fid);
        }
        if (fid > 0) {
            // Publish fid before registering so a fast worker still
            // sees the real id (complete_fiber loads with acquire).
            fid_holder->store(fid, std::memory_order_release);
            std::scoped_lock<std::mutex> lock(s_fiber_results_mtx);
            s_fiber_results[fid] = FiberResult{std::move(result_ptr), false};
            return make_int(fid);
        }
        return make_bool(false);
    });
}
void RegSplitParts::register_messaging_fiber_lifecycle_primitives(PrimRegistrar add,
                                                                  Evaluator& ev) {
    // Issue #2656: which backend (fiber:spawn) will use right now.
    // "scheduler" | "thread" — denseness hosts can assert concurrent path.
    ev.primitives().add_hidden("qr:fiber-backend", [](const auto&) -> EvalValue {
        // Interned at call time via make_string of heap push is heavier;
        // return a small int enum for probes + keep string via display path
        // optional. Use 1=scheduler, 2=thread (always one of these when
        // capability allows; capability deny is only on spawn).
        if (aura::messaging::g_fiber_spawn)
            return make_int(1); // scheduler
        return make_int(2);     // thread fallback (CLI denseness)
    });
    // (fiber:cancel fiber-id) -- request cooperative cancellation of ONE fiber.
    //
    // Issue #4708: before this a host had only a shared 'stop' flag that
    // workers polled between turns (or orch:scope-cancel-all). A worker
    // stopped mid-turn kept its claim, and a fiber parked inside a body
    // could not be stopped at all.
    //
    //   #t    -- request accepted for a live fiber (either backend)
    //   #f    -- no live fiber with that id (unknown / already done)
    //   error -- bad arg, or capability denial under sandbox
    //
    // The request is observed at the target's next safepoint: fiber:yield,
    // the fiber-parking channel prims (send / recv), and
    // the fiber:join wait. The observing body gets a catchable condition
    // ("fiber-cancelled: ...") so try/catch cleanup can run; an uncaught
    // condition is the body result, which fiber:join returns.
    add("fiber:cancel", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty() || !is_int(a[0]))
            return make_primitive_error(ev.string_heap_, ev.error_values_,
                                        "fiber:cancel: usage: (fiber:cancel fiber-id)",
                                        ev.primitive_error_counter_ptr());
        // Issue #1294 Phase 1: same capability gate as fiber:spawn.
        if (ev.sandbox_mode() && !ev.has_capability(aura::compiler::security::kCapFiber) &&
            !ev.has_capability(aura::compiler::security::kCapWildcard)) {
            ev.bump_capability_denial();
            return ev.make_refusal_error("capability denied: fiber required");
        }
        const auto fid = static_cast<int64_t>(as_int(a[0]));
        if (fid == 0)
            return make_bool(false);
        if (aura::messaging::g_fiber_lookup) {
            // Scheduler backend: Fiber already carries the #1584
            // cooperative cancel flag; also record it here so the
            // safepoint helper is backend-agnostic.
            auto* target = static_cast<aura::serve::Fiber*>(aura::messaging::g_fiber_lookup(fid));
            if (!target || target->is_done())
                return make_bool(false);
            target->request_cancel();
            fiber_cancel_request(fid);
            // Nudge a PARKED fiber: a Waiting fiber is woken by a 1-byte
            // write to its eventfd (the scheduler wake protocol). A
            // spurious wake is legal -- the parking loops re-check their
            // predicate after every wake (#4176).
            // Issue #5716: also poke io_park_handoff so a fiber mid-yield into
            // wait_fd re-queues immediately via Owed instead of parking.
            (void)target->note_io_park_ready();
            if (target->state() == aura::serve::FiberState::Waiting)
                target->set_state(aura::serve::FiberState::Ready);
            const int evfd = target->eventfd();
            if (evfd >= 0) {
                std::uint64_t one = 1;
                (void)::write(evfd, &one, sizeof(one));
            }
            return make_bool(true);
        }
        // Thread backend: the worker observes the flag at its next
        // safepoint. notify_all wakes a joiner blocked on the cv so it can
        // re-check its own cancellation promptly.
        {
            std::scoped_lock<std::mutex> lock(s_fiber_results_mtx);
            auto it = s_fiber_results.find(fid);
            if (it == s_fiber_results.end() || it->second.ready)
                return make_bool(false);
        }
        fiber_cancel_request(fid);
        s_fiber_results_cv.notify_all();
        return make_bool(true);
    });
    // (fiber:yield) — Yield current fiber to scheduler (serve mode only)
    // Uses g_fiber_yield callback if available.
    //
    // Issue #4699: a cooperative yield must hand the turn to a sibling
    // fiber, not run the body to completion. Two parts:
    //
    // 1. The body mutex is released across the yield (the same protocol
    //    as the fiber:join wait). The sibling body that runs next needs
    //    that mutex, and on a single worker it runs on the SAME OS thread:
    //    holding it across the yield would self-deadlock the worker.
    // 2. In the CLI thread backend there is no scheduler that hands the
    //    worker over, so the yielding body waits until a sibling body has
    //    taken the mutex over (CliBodyYieldHandoff). Without that wait the
    //    yielding body re-acquires the mutex itself (barging) and the
    //    bodies stay run-to-completion.
    //
    // In the scheduler backend the serve-layer FIFO ready queue
    // (serve/worker.cpp) does the hand-off: the yielded fiber is
    // re-dispatched behind the siblings that are already ready.
    //
    // Issue #5055: since #4717 the CLI thread backend runs each fiber
    // body on its OWN OS thread, so no sibling ever queues on the commit
    // mutex and the CliBodyYieldHandoff degrades to a plain OS-thread
    // yield (see the #4728 branch below). In THAT backend `fiber:yield`
    // does NOT hand the turn to a sibling: the bodies run CONCURRENTLY.
    // A shared global mutated from two bodies is therefore a data race
    // (a read-modify-write loses updates — measured 9 -> 6/8 turns).
    // docs/stdlib/fiber-spawn.md documents the execution model and the
    // safe way to share state (the per-fiber COW overlay).
    add("fiber:yield", [&ev](const auto&) -> EvalValue {
        // Issue #4708: the yield is the primary cancellation safepoint. A
        // cancelled body raises a catchable condition here BEFORE the
        // hand-off, so try/catch cleanup runs on the fiber's own stack.
        if (auto cancel_cond = fiber_cancel_safepoint(ev, ev.string_heap_, ev.error_values_,
                                                      ev.primitive_error_counter_ptr()))
            return *cancel_cond;
        const bool scheduler_backend = aura::messaging::g_fiber_yield != nullptr;
        CliBodyYieldHandoff body_handoff(!scheduler_backend);
        if (aura::messaging::g_fiber_yield) {
            aura::messaging::g_fiber_yield();
        }
        return make_void();
    });
    // (fiber:sleep ms) — wait ms milliseconds without burning the thread.
    // Issue #5414: the one kernel primitive a timer needs. Every deadline in
    // lib/std used to be a yield loop on the steady clock (orch-wait-sec),
    // which is not a sleep: on the thread backend fiber:yield is a no-op, so
    // the loop spins, and a fiber on the scheduler could not wait without
    // re-queuing itself.
    //
    //   scheduler fiber that may park (--serve-async, an orch agent body):
    //       a timed park — Waiting with a park deadline the IO loop honours
    //       (the mailbox recv protocol). The worker stays free, and a
    //       (fiber:cancel) lands at once through the eventfd nudge.
    //   anything else (a CLI thread-backend body, the host thread, a fiber
    //       inside a live mutation boundary, where a yield is refused):
    //       the OS thread sleeps in slices of at most kSliceMs and looks
    //       for a cancel request between slices.
    //
    //   #t     the whole interval elapsed
    //   error  a bad argument, or the 'fiber-cancelled' condition
    register_prim(
        add, ev, "fiber:sleep",
        [&ev](std::span<const EvalValue> a) -> EvalValue {
            constexpr std::int64_t kSliceMs = 20;       // cancel latency, slice path
            constexpr std::int64_t kMaxMs = 86'400'000; // one day
            if (a.empty() || !is_int(a[0]) || as_int(a[0]) < 0 || as_int(a[0]) > kMaxMs) {
                return make_primitive_error(
                    ev.string_heap_, ev.error_values_,
                    "fiber:sleep: usage: (fiber:sleep ms), 0 <= ms <= 86400000",
                    ev.primitive_error_counter_ptr());
            }
            // Issue #5446: a sleeping server fiber is the natural place to
            // reclaim CLI thread-fibers whose bodies already exited. Without
            // this a burst of short HTTP fibers leaves their stacks and
            // fiber-private arenas until the next spawn or join, which under a
            // long-running server is indistinguishable from a leak. Joining
            // frees the memory to the allocator but not to the OS, so a
            // server that has served a burst reports the high-water RSS
            // forever; trim at most once a second (#5907).
            const bool reaped_thread_fibers = reap_exited_thread_fibers(ev);
            {
                static std::atomic<std::int64_t> last_trim_ms{0};
                static std::atomic<bool> trim_due{false};
                if (reaped_thread_fibers)
                    trim_due.store(true, std::memory_order_relaxed);
                const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::steady_clock::now().time_since_epoch())
                                        .count();
                auto prev = last_trim_ms.load(std::memory_order_relaxed);
                if (trim_due.load(std::memory_order_relaxed) &&
                    now_ms - prev >= ::aura::scale::kThousand &&
                    trim_due.exchange(false, std::memory_order_relaxed) &&
                    last_trim_ms.compare_exchange_strong(prev, now_ms, std::memory_order_relaxed)) {
                    aura::memory::reclaim_allocator_pages_force();
                }
            }
            auto* self = aura::serve::g_current_fiber;
            aura::perf_obs::FiberBlockScope block_scope_a(aura::perf_obs::BlockCategory::Blocking,
                                                          "fiber:sleep");
            const auto wake =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(as_int(a[0]));
            for (;;) {
                // The wait is a cancellation safepoint: a request that is
                // already pending answers now; one that lands during the
                // wait answers at the next check.
                if (auto cancel_cond = fiber_cancel_safepoint(ev, ev.string_heap_, ev.error_values_,
                                                              ev.primitive_error_counter_ptr()))
                    return *cancel_cond;
                const auto now = std::chrono::steady_clock::now();
                if (now >= wake)
                    return make_bool(true);
                // Ceil to ms: truncation turned a 1 ms sleep into sleep_for(0)
                // and burned the whole millisecond spinning in this loop.
                const auto left_ns =
                    std::chrono::duration_cast<std::chrono::nanoseconds>(wake - now).count();
                const auto left_ms =
                    (left_ns + ::aura::scale::kRoundedMillisecondNs) / ::aura::scale::kOneMillion;
                // Issue #6016: only a real scheduler-owned fiber can park on
                // a deadline; a thread-backend fiber has no owner scheduler
                // and Fiber::yield is a no-op there, which turned every
                // (fiber:sleep 1) poll into a busy spin. Fall through to the
                // OS sleep path for thread backend bodies.
                const bool scheduler_park = self != nullptr && self->deadline_park_supported() &&
                                            aura::messaging::g_fiber_yield != nullptr &&
                                            channel_can_park_fiber();
                if (scheduler_park) {
                    self->set_wait_kind("fiber-sleep", static_cast<std::uint64_t>(
                                                           std::max<std::int64_t>(1, left_ms)));
                    self->set_state(aura::serve::FiberState::Waiting);
                    self->set_park_deadline_ms(
                        static_cast<int>(std::max<std::int64_t>(1, left_ms)));
                    aura::serve::Fiber::yield(aura::serve::YieldReason::Explicit);
                    self->clear_park_deadline();
                    self->set_state(aura::serve::FiberState::Running);
                } else {
                    {
                        TwPlainPark park_a; // #5274: certified park across the blocking wait
                        // For 1 ms polls sleep_until the exact deadline: a
                        // sleep_for(ceil) iteration that wakes a few us early
                        // ran a second 1 ms sleep (~2.9 ms wall per call).
                        if (left_ms > kSliceMs)
                            std::this_thread::sleep_for(std::chrono::milliseconds(kSliceMs));
                        else
                            std::this_thread::sleep_until(wake);
                    }
                    // Issue #5915: this plain thread is the idle parent a
                    // long-lived server's fiber bodies defer collection to
                    // (#4758). A parked parent is not markable by a body's
                    // sweep, so without this the bodies stand down forever and
                    // a keep-alive connection's per-request garbage grows the
                    // heap while the loop only sleeps. Take the due cycle here,
                    // between slices, like the blocked accept/waitpid paths.
                    ev.reclaim_tw_at_blocked_wait();
                }
            }
        },
        [] {
            aura::compiler::PrimSpec s = aura::compiler::impure_general(
                1, "(ms:int) -> bool",
                "Wait ms milliseconds without burning the thread. A scheduler fiber parks "
                "with a deadline; another thread sleeps in slices. Cancellable: answers the "
                "fiber-cancelled condition when (fiber:cancel) lands during the wait. #t "
                "once the whole interval elapsed.");
            s.safety_flags = aura::compiler::kPrimSafetyFiber;
            return s;
        }());
    // (mutate :session-create name) — Create a new isolated session (serve mode only)
    // Returns #t on success, #f in stdin mode or if name already exists
    ev.primitives().add_hidden(
        "mw:session-create", [&ev](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty() || !is_string(a[0]))
                return make_bool(false);
            auto& name = ev.mutable_string_at(as_string_idx(a[0]));
            if (!aura::messaging::g_session_create || !(*aura::messaging::g_session_create))
                return make_bool(false);
            return make_bool((*aura::messaging::g_session_create)(name));
        });
    // (_agent:spawn name) — Create a new named agent session (internal primitive)
    // Called by the Aura-level agent:spawn wrapper.
    // In serve mode: creates a full cross-session agent via g_session_create.
    // In stdin mode: creates a lightweight in-process agent with a mailbox.
    // Returns the agent name on success, or error on failure.
    add("_agent:spawn", [&ev](std::span<const EvalValue> a) -> EvalValue {
        // local merr removed; now centralized make_merr (phase complete)
        if (a.empty() || !is_string(a[0]))
            return ev.make_merr("bad-arg", "usage: (agent:spawn name)");
        auto& name = ev.mutable_string_at(as_string_idx(a[0]));
        if (name.empty())
            return ev.make_merr("bad-arg", "agent name must not be empty");
        // Try serve-mode first (full session isolation)
        if (aura::messaging::g_session_create && *aura::messaging::g_session_create) {
            if ((*aura::messaging::g_session_create)(name)) {
                auto sidx = ev.string_heap_.mint(name);
                return make_string(sidx);
            }
            return ev.make_merr("create-failed",
                                std::string("could not create session \"") + name + "\"");
        }
        // Stdin/pipe mode: lightweight in-process agent via Aura-level *agents* registry
        // The Aura-level agent:spawn wraps this C++ primitive and falls back to
        // the *agents* registry when g_session_create is unavailable.
        return ev.make_merr("no-serve", "agent:spawn requires serve mode or a local handler");
    });
}
void RegSplitParts::register_messaging_fiber_join_primitive(PrimRegistrar add, Evaluator& ev) {
    // (fiber:join fiber-id) — Wait for a fiber to complete and return its result.
    //
    // Issue #119: replaces the previous 200k-iteration spin-wait
    // (unreliable for slow fibers / heavily loaded schedulers)
    // with a proper blocking mechanism. Two paths:
    //
    // 1. **stdin mode** (no fiber scheduler): the OS thread
    //    blocks on s_fiber_results_cv via wait_for (200s ceiling
    //    via wait_for's timeout). Woken by the worker that
    //    completes the target fiber. Zero CPU burn during the
    //    wait. (This path was already in #109 5b; preserved.)
    //
    // 2. **serve-async mode** (fiber scheduler active): the
    //    joiner fiber registers itself on the target's
    //    joiner_map_ via the new g_fiber_lookup +
    //    Scheduler::add_joiner API. When the target completes,
    //    Scheduler::on_fiber_done writes a 1 to the joiner's
    //    eventfd, which is registered with the IO thread's
    //    epoll — the IO thread resumes the joiner via
    //    wait_map_ lookup. The joiner yields (yield reason:
    //    BlockingIO — unstealable), the IO thread picks up
    //    the eventfd notification, and the joiner is resumed
    //    in the next dispatch cycle. No spin, no busy poll.
    //
    // Both paths share the same s_fiber_results entry / ready
    // flag, so the result-fetch-and-erase is unchanged.
    add("fiber:join", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty() || !is_int(a[0]))
            return make_bool(false);
        auto fid = static_cast<int64_t>(as_int(a[0]));
        // Issue #5446: reclaim finished threads first; a target that already
        // exited is joined here and only its result waits below.
        reap_exited_thread_fibers(ev);
        // Issue #4839 / #4872: an already-joined fid (or one that can never be
        // published) answers at once; see fiber_join_cached_result.
        if (auto cached = fiber_join_cached_result(ev, fid))
            return *cached;
        // Issue #4697: release the pending body root once this join has
        // consumed the fiber (the body has run). The root is the
        // evaluator's pinned-closure watermark, so the release is safe
        // from any thread: the watermark is restored only when the last
        // pending fiber is done.
        struct PendingBodyRootRelease : ::aura::core::NoCopy {
            void* ev;
            std::uint64_t fid;
            ~PendingBodyRootRelease() {
                aura_fiber_release_pending_body(ev, fid);
                // Issue #4778: a joined body no longer drives a worldline.
                workspace_driver_release_fiber(fid);
            }
        };
        const PendingBodyRootRelease pending_body_root_release{
            {}, static_cast<void*>(&ev), static_cast<std::uint64_t>(fid)};
        auto is_ready = [fid] {
            auto it = s_fiber_results.find(fid);
            return it != s_fiber_results.end() && it->second.ready;
        };
        // Issue #164 sub-fix #4: capture the workspace's
        // ev.defuse_version_ at the start of the join, so we can
        // re-check it at wakeup to detect mutations that
        // happened DURING the join. Set to 0 at the start means
        // the post-wait check is "first join ever or just reset"
        // — guarded by `!= 0` so we don't false-positive on the
        // initial state.
        ev.defuse_version_at_wait_ = ev.defuse_version_.load(std::memory_order_relaxed);
        if (aura::messaging::g_fiber_yield && aura::messaging::g_fiber_lookup) {
            // Issue #119: serve-async proper-blocking path.
            //
            // 1. Check if the target is already done. If so, skip
            //    the joiner registration and go straight to
            //    result fetch.
            // 2. Register this fiber (the joiner) on the target's
            //    joiner_map via Scheduler::add_joiner.
            // 3. Yield with BlockingIO (unstealable) so the
            //    scheduler parks the joiner. The target's
            //    on_fiber_done wakes the joiner via eventfd;
            //    the IO thread's epoll resumes the joiner.
            // 4. After wakeup, unregister from joiner_map and
            //    fetch the result.
            auto* target = static_cast<aura::serve::Fiber*>(aura::messaging::g_fiber_lookup(fid));
            if (!target) {
                // Target fiber not found. Fall through to the
                // stdin-style result-fetch path: if a result
                // exists, return it; otherwise return void.
                std::scoped_lock<std::mutex> lock(s_fiber_results_mtx);
                auto it = s_fiber_results.find(fid);
                if (it == s_fiber_results.end())
                    return make_void();
                if (!it->second.ready)
                    return make_void();
            } else if (!target->is_done()) {
                // Target is alive. Register the joiner and
                // yield. We need to schedule the unregister for
                // after the wakeup — keep the target id on this
                // fiber's stack frame, not in thread_local state.
                // Issue #6002: a BlockingIO park can be woken on a
                // different worker after work-stealing migration;
                // thread_local state belongs to the worker, so the
                // post-yield remove_joiner used a wrong/zero id and
                // left a stale raw Fiber* in joiner_map_. The stack
                // frame moves with the fiber, so a plain local is
                // migration-invariant.
                std::uint64_t joiner_target_id = 0;
                struct JoinerMapCleanup {
                    std::uint64_t target_id = 0;
                    aura::serve::Fiber* joiner = nullptr;
                    ~JoinerMapCleanup() {
                        if (target_id != 0 && joiner != nullptr &&
                            aura::serve::g_scheduler != nullptr)
                            aura::serve::g_scheduler->remove_joiner(target_id, joiner);
                    }
                } joiner_cleanup;
                // Issue #4176: the BlockingIO park is a *wait
                // protocol*, not a one-shot wake. Spurious eventfd
                // wakes are legal (stdin-event broadcast across
                // wait_map_, recycled wake fds) and a wake that finds
                // the target still running must re-register and
                // re-park. The old single-shot shape treated ANY wake
                // as target-done: it removed the joiner, observed a
                // not-ready result slot, ERASED the pending slot and
                // returned void — the orphaned child kept the denseness
                // body mutex and the next spawn's body blocked on it
                // while running on the worker → permanent serve-async
                // sock stall (no reply, IO thread idle in ep_poll).
                // Mirrors the Fiber::join wait loop (predicate
                // re-checked after every wake). Escapes: target done,
                // target reclaimed (reap wakes the joiner once;
                // is_done() never fires), or target unregistered
                // (re-resolve via g_fiber_lookup → fall through to the
                // result fetch).
                // Issue #4176: capture the joiner fiber pointer ONCE,
                // before any yield. Re-reading thread_local g_current_fiber
                // after a BlockingIO park is unsafe: the compiler may cache
                // the TLS base (mrs tpidr_el0) across Fiber::yield, and the
                // joiner can be woken on a DIFFERENT worker after
                // work-stealing migration. The stale base then reads null,
                // add_joiner(..., nullptr) returns false, and the join
                // degrades / busy-spins (sock stall, IO thread idle in
                // ep_poll). `joiner_fiber` is migration-invariant.
                auto* joiner_fiber = aura::serve::g_current_fiber;
                // Issue #6333: a fiber holding a real MutationBoundaryGuard must
                // not enter the join wait loop with the hold live — Fiber::yield
                // would be rejected (#5991/#2554), spinning the worker, starving
                // a same-worker child, or deadlocking a child needing
                // workspace_mtx_. Release the outermost hold and fail-close the
                // in-flight mutation before parking (same contract as channel/IO
                // waits, #5274). Soft orch windows (real_depth == 0) have no
                // outermost Guard so this is a no-op (#4853).
                if (!channel_can_park_fiber())
                    (void)aura_mutation_hold_release_before_block();
                while (true) {
                    // Issue #4708: a cancelled JOINER stops waiting and
                    // raises the same catchable condition instead of
                    // parking until the target finishes.
                    if (joiner_fiber &&
                        fiber_cancel_take(static_cast<int64_t>(joiner_fiber->id()))) {
                        return fiber_cancel_condition_value(ev, ev.string_heap_, ev.error_values_,
                                                            ev.primitive_error_counter_ptr());
                    }
                    // Issue #6340: re-resolve target BEFORE dereferencing across yield
                    // so an auto-retired Done fiber is never dereferenced.
                    target = static_cast<aura::serve::Fiber*>(aura::messaging::g_fiber_lookup(fid));
                    if (!target || target->is_done() || target->is_reclaimed())
                        break;
                    if (!(aura::serve::g_scheduler &&
                          aura::serve::g_scheduler->add_joiner(static_cast<std::uint64_t>(fid),
                                                               joiner_fiber)))
                        break;
                    joiner_target_id = static_cast<std::uint64_t>(fid);
                    joiner_cleanup.target_id = joiner_target_id;
                    joiner_cleanup.joiner = joiner_fiber;
                    // Issue #2869 / #4053: unlock denseness body mutex across
                    // the join wait so a nested denseness child can run.
                    CliBodyLockJoinGuard body_join_guard;
                    // Yield with BlockingIO so the scheduler
                    // doesn't steal this fiber while we wait.
                    const auto bio_before =
                        joiner_fiber ? joiner_fiber->yield_blocking_io_count() : 0;
                    aura::serve::Fiber::yield(aura::serve::YieldReason::BlockingIO);
                    // Issue #6333: every wait iteration must either yield the
                    // worker or exit; never busy-spin on a rejected yield.
                    const bool yielded =
                        !joiner_fiber || joiner_fiber->yield_blocking_io_count() > bio_before;
                    contract_assert(yielded);
                    if (!yielded) {
                        aura::serve::g_scheduler->remove_joiner(joiner_target_id, joiner_fiber);
                        joiner_target_id = 0;
                        joiner_cleanup.target_id = 0;
                        break;
                    }
                    // After wakeup: either the target's on_fiber_done
                    // wrote our eventfd (target done — fetch below),
                    // or a spurious/early wake fired (loop re-parks).
                    // remove_joiner uses the stable local id; the RAII
                    // cleanup covers every return/exception path too.
                    aura::serve::g_scheduler->remove_joiner(joiner_target_id, joiner_fiber);
                    joiner_target_id = 0;
                    joiner_cleanup.target_id = 0;
                }
                // (If add_joiner failed — e.g. target was
                // destroyed between the lookup and the add —
                // we fall through to the result fetch below.
                // The fetch will find no entry and return void,
                // which is the correct error behavior.)
            }
            // else: target is already done. Skip the join — go
            // straight to the result fetch below.
        } else if (aura::messaging::g_fiber_yield) {
            // Issue #164: serve-async but no fiber_lookup. The
            // previous implementation did a 200k-iteration spin
            // with g_fiber_yield between iterations. This is a
            // bug:
            //   - Wastes CPU even with yield (the test reproduces
            //     5-15% CPU burn under 50+ fibers with mutations)
            //   - Creates transient ev.defuse_version_ ↔ workspace
            //     inconsistency: while spinning, mutate:*
            //     primitives may have incremented ev.defuse_version_
            //     (twice — once before and once after the
            //     mutation) and the joiner's view of the workspace
            //     is now stale.
            //   - Degrades to old behavior silently when
            //     g_fiber_lookup is missing (e.g. test contexts
            //     where the fiber scheduler hook isn't installed).
            //
            // The fix: degrade cleanly to the stdin-style
            // blocking wait on s_fiber_results_cv. The cv
            // semantics are already tested (Issue #109 5b) and
            // give us zero-CPU blocking. This is the "clean
            // degradation" option from the issue AC.
            //
            // Tradeoff: slower wakeup than the proper-blocking
            // path (cv needs a notify_all + epoll cycle vs the
            // eventfd + epoll cycle), but ZERO CPU burn during
            // the wait, and no version inconsistency.
            std::println(std::cerr, "[fiber:join] WARN: serve-async mode without g_fiber_lookup; "
                                    "degrading to cv-based blocking. This is a misconfiguration "
                                    "in production; check the fiber scheduler hook installation.");
            // Issue #2869: unlock CLI body mutex while waiting (nested join).
            CliBodyLockJoinGuard body_join_guard;
            // Issue #5729: this joiner reads and writes no EvalValue until the
            // loop exits, so its plain tree-walker segment is certifiable for
            // the whole wait. Without the park a fiber body's sweep stands
            // down for as long as the join blocks (the #5274 shape), so the
            // body's allocations are never reclaimed while it runs. Declared
            // before the lock guard so the mutex is released before unpark.
            // Issue #6333: release any real MutationBoundary hold (fail-closed)
            // before blocking on the cv so a child needing workspace_mtx_ cannot
            // deadlock.
            if (!channel_can_park_fiber())
                (void)aura_mutation_hold_release_before_block();
            TwPlainPark park_b;
            std::unique_lock<std::mutex> lock(s_fiber_results_mtx);
            // Issue #4708: the wait is cancellation-aware -- a cancelled
            // joiner returns the catchable condition instead of sitting on
            // the cv until the target publishes (or the 200s ceiling).
            const auto join_deadline =
                std::chrono::steady_clock::now() + std::chrono::seconds(::aura::scale::kTwoHundred);
            while (!is_ready()) {
                if (fiber_cancel_take(current_fiber_body_id()))
                    return fiber_cancel_condition_value(ev, ev.string_heap_, ev.error_values_,
                                                        ev.primitive_error_counter_ptr());
                if (std::chrono::steady_clock::now() >= join_deadline)
                    break;
                s_fiber_results_cv.wait_for(lock, std::chrono::milliseconds(::aura::scale::kFifty));
            }
        } else {
            // Stdin mode: real blocking wait on the cv. 200s
            // ceiling via wait_for (returns false on timeout,
            // true on notify).
            //
            // Issue #2869: if this join runs inside a thread-backend
            // fiber body that holds s_cli_commit_mtx,
            // release it for the wait so the child can acquire the
            // mutex and complete. Relock after wakeup (RAII).
            CliBodyLockJoinGuard body_join_guard;
            const auto join_deadline =
                std::chrono::steady_clock::now() + std::chrono::seconds(::aura::scale::kTwoHundred);
            if (aura::serve::g_current_fiber != nullptr) {
                // Issue #4842: this join runs on a SCHEDULER fiber (an orch
                // agent body under --load). A cv wait here blocks the worker
                // thread that has to run the child: a scope body enqueued on
                // that worker (the FIFO start lane, #4851) can then never
                // run, and the body's inner scope-join-all waits out its
                // whole :timeout-ms. Hand the worker back instead - the same
                // Explicit-yield poll Fiber::join uses for a deadline wait.
                // #4853: allow that yield inside the soft orch body window
                // (it re-queues the fiber as Ready, so it always resumes).
                auto* self = aura::serve::g_current_fiber;
                // Issue #6333: release any real MutationBoundary hold (fail-closed)
                // before yielding; soft orch windows (#4853, real_depth == 0) have
                // no outermost Guard so this is a no-op.
                if (!channel_can_park_fiber())
                    (void)aura_mutation_hold_release_before_block();
                ev.release_cli_spawn_gate_on_owner_thread();
                const bool prev_join_allow = self->join_wait_yield_allowed();
                self->set_join_wait_yield_allowed(true);
                struct JoinYieldAllowReset : ::aura::core::NoCopy {
                    aura::serve::Fiber* f;
                    bool prev;
                    ~JoinYieldAllowReset() { f->set_join_wait_yield_allowed(prev); }
                } allow_reset{{}, self, prev_join_allow};
                while (true) {
                    {
                        std::scoped_lock<std::mutex> lock(s_fiber_results_mtx);
                        if (is_ready())
                            break;
                    }
                    if (fiber_cancel_take(current_fiber_body_id()))
                        return fiber_cancel_condition_value(ev, ev.string_heap_, ev.error_values_,
                                                            ev.primitive_error_counter_ptr());
                    if (std::chrono::steady_clock::now() >= join_deadline)
                        break;
                    const auto exp_before = self->yield_explicit_count();
                    aura::serve::Fiber::yield(aura::serve::YieldReason::Explicit);
                    // Issue #6333: every wait iteration must either yield the
                    // worker or exit; never busy-spin on a rejected yield.
                    const bool yielded = self->yield_explicit_count() > exp_before;
                    contract_assert(yielded);
                    if (!yielded)
                        break;
                }
            } else {
                // Issue #5729: same certified park as the fallback branch
                // above: a plain CLI main thread joining a thread-backend
                // fiber must not block that fiber's file-heap sweeps.
                // Issue #6333: release any real MutationBoundary hold (fail-closed)
                // before blocking on the cv so a thread-backend child needing
                // workspace_mtx_ cannot deadlock.
                if (!channel_can_park_fiber())
                    (void)aura_mutation_hold_release_before_block();
                TwPlainPark park_b;
                ev.release_cli_spawn_gate_on_owner_thread();
                std::unique_lock<std::mutex> lock(s_fiber_results_mtx);
                // Issue #4708: the wait is cancellation-aware -- a cancelled
                // joiner returns the catchable condition instead of sitting on
                // the cv until the target publishes (or the 200s ceiling).
                while (!is_ready()) {
                    if (fiber_cancel_take(current_fiber_body_id()))
                        return fiber_cancel_condition_value(ev, ev.string_heap_, ev.error_values_,
                                                            ev.primitive_error_counter_ptr());
                    if (std::chrono::steady_clock::now() >= join_deadline)
                        break;
                    const auto join_wait_ms =
                        aura_active_fiber_private_frames_probe() > 0 ? 5 : ::aura::scale::kTwenty;
                    const auto st =
                        s_fiber_results_cv.wait_for(lock, std::chrono::milliseconds(join_wait_ms));
                    // Issue #5761: the bodies defer their sweeps to this parked
                    // parent (#4758); it used to take them only after the join
                    // returned, so a long body (or several) ran with no
                    // collection at all. Step out of the park between slices and
                    // take a due collection here, then park again.
                    if (st == std::cv_status::timeout && !is_ready() &&
                        ev.tw_blocked_wait_reclaim_due()) {
                        lock.unlock();
                        park_b.unpark();
                        aura_tw_blocked_wait_keep_pairs_begin();
                        ev.reclaim_tw_at_blocked_wait();
                        aura_tw_blocked_wait_keep_pairs_end();
                        park_b.repark();
                        lock.lock();
                    }
                }
            }
        }
        return fiber_join_publish_result(ev, fid);
    });
}
EvalValue RegSplitParts::fiber_join_publish_result(Evaluator& ev, std::int64_t fid) {
    ev.release_cli_spawn_gate_on_owner_thread();
    // Issue #5099: the pending-body pin is released when this join returns
    // (PendingBodyRootRelease). Arm a sweep so the next opcode reclaims that
    // body closure's capture frame without an explicit (gc). The counter
    // only grows by frames that were not already on the freelist (#5100).
    ev.arm_file_heap_reclaim_trigger(/*force=*/false);
    // Result is ready (or timed out). Fetch and return.
    std::shared_ptr<std::optional<EvalValue>> result_ptr;
    {
        std::scoped_lock<std::mutex> lock(s_fiber_results_mtx);
        auto it = s_fiber_results.find(fid);
        if (it == s_fiber_results.end())
            return make_void();
        if (!it->second.ready || !it->second.value || !it->second.value->has_value()) {
            s_fiber_results.erase(it);
            // 2026-12-09 issue-farm 4/4: "the body produced no value" must not be silent.
            // Returning void here bound the caller to () and the loss only
            // surfaced later as an unrelated type error (issue-farm 4/4,
            // AC21: "expected Int, got Void"). Name the fiber instead, so a
            // dropped body is diagnosable at the join.
            return make_primitive_error(ev.string_heap_, ev.error_values_,
                                        std::format("fiber:join: fiber {} produced no result "
                                                    "(body did not run, or the join timed out)",
                                                    fid),
                                        ev.primitive_error_counter_ptr());
        }
        result_ptr = std::move(it->second.value);
        s_fiber_results.erase(it);
        // Issue #4839: remember the published value for later joins.
        // Issue #4854: bounded FIFO — the cache is a convenience, not an
        // ownership record; retaining every fiber was a linear leak and
        // made each (gc-heap) walk the whole history.
        {
            auto* owner = static_cast<const void*>(&ev);
            auto& joined = s_fiber_joined[owner];
            auto& order = s_fiber_joined_order[owner];
            joined[fid] = **result_ptr;
            order.push_back(fid);
            while (order.size() > kFiberJoinedCacheCap) {
                joined.erase(order.front());
                order.pop_front();
            }
        }
        // Issue #4708: the fiber is joined -- drop its cancel state.
        fiber_cancel_forget(fid);
    }
    // Issue #3394: join the thread-backend worker now that its body
    // has published (registry miss = scheduler backend, no-op).
    // Extract under the registry mutex, join outside it so a slow
    // body tail cannot hold the registry hostage.
    {
        std::thread worker;
        {
            std::scoped_lock<std::mutex> lock(s_thread_fiber_threads_mtx);
            auto it = s_thread_fiber_threads.find(fid);
            if (it != s_thread_fiber_threads.end()) {
                worker = std::move(it->second.second);
                s_thread_fiber_threads.erase(it);
            }
        }
        if (worker.joinable())
            worker.join();
    }
    // Issue #5292: a thread-backend body's exit slices stand down while this
    // parent is parked in fiber:join (#4758), and a top-level join may return
    // without another IR/TW safepoint. The worker is joined (or was reaped)
    // here, so the parent is the only walker left: advance the due window
    // before returning so the body's dead high-water reaches the reclaim
    // trigger and its pair tail is trimmed.
    if ((static_cast<std::uint64_t>(fid) & ::aura::scale::kThreadFiberIdBaseU) != 0 &&
        ev.tw_reclaim_due())
        (void)ev.reclaim_tw_fiber_exit_slices();
    // Issue #164 sub-fix #4: re-validate ev.defuse_version_ after
    // wakeup. While the joiner was blocked (via the proper-
    // blocking path OR the cv-degradation path), mutate:*
    // primitives in OTHER fibers may have incremented
    // ev.defuse_version_ (twice per mutation: once before and
    // once after, with a yield_mutation_boundary between).
    //
    // A mismatch between the version we observed at join start
    // and the version we observe at join wakeup means the
    // workspace mutated during the join — which is the
    // transient inconsistency the issue calls out.
    //
    // The fix: capture the version at the start of the wait,
    // re-check at the end. On mismatch, emit a loud warning
    // (stderr) so the operator sees the inconsistency. We
    // do NOT abort — the result is still valid; the warning
    // is for observability. Future work could surface this
    // as a structured diagnostic.
    //
    // The captured version is updated only when the wait
    // actually happened (i.e., the joiner didn't fast-path
    // the already-done target). For fast-path joins, there's
    // no wait, so no re-validation needed.
    auto dv_now = ev.defuse_version_.load(std::memory_order_acquire);
    if (ev.defuse_version_at_wait_ != dv_now && ev.defuse_version_at_wait_ != 0) {
        std::println(std::cerr,
                     "[fiber:join] WARN: workspace mutated during join "
                     "(defuse_version {} -> {}). The joiner resumed after "
                     "concurrent mutate:* primitives. Result is still valid; "
                     "re-validate callers if they depend on workspace state.",
                     ev.defuse_version_at_wait_, dv_now);
    }
    ev.defuse_version_at_wait_ = 0; // reset for next join
    return std::move(**result_ptr);
}
std::optional<EvalValue> RegSplitParts::fiber_join_cached_result(Evaluator& ev, std::int64_t fid) {
    // Issue #4839: already joined once? Return the cached value (a
    // raised value is cached as that Error value, so a second join
    // re-raises it). Checked under the same mutex as registration.
    //
    // Issue #4872: a fid that is in neither the result registry nor the
    // bounded repeat-join cache can never be published: fiber:spawn
    // registers s_fiber_results[fid] before it returns the fid, and a
    // join erases it. So it is an older repeat join whose cache entry
    // the FIFO evicted (more than kFiberJoinedCacheCap other joins
    // since), or a fid fiber:spawn never returned. Both answer void at
    // once -- the stdin/thread wait paths below would otherwise poll for
    // a result that cannot arrive (the 200 s deadline, or forever on a
    // scheduler joiner). The one exception is a live scheduler fiber
    // that has no fiber:spawn result slot (serve-async join on a raw
    // fiber id): that keeps the wait-for-done path below.
    {
        bool unknown = false;
        {
            std::scoped_lock<std::mutex> lock(s_fiber_results_mtx);
            if (s_fiber_results.find(fid) == s_fiber_results.end()) {
                auto oit = s_fiber_joined.find(static_cast<const void*>(&ev));
                if (oit != s_fiber_joined.end()) {
                    auto jit = oit->second.find(fid);
                    if (jit != oit->second.end())
                        return jit->second;
                }
                unknown = true;
            }
        }
        if (unknown) {
            if (!(aura::messaging::g_fiber_yield && aura::messaging::g_fiber_lookup &&
                  aura::messaging::g_fiber_lookup(fid) != nullptr))
                return make_void();
        }
    }
    return std::nullopt;
}
void RegSplitParts::register_messaging_scheduler_primitives(PrimRegistrar add, Evaluator& ev) {
    // ── orch:metrics — scheduler metrics (Issue #32) ─────────────
    // (orch:metrics) → Returns a JSON string with scheduler counters.
    // Fields: fibers_spawned, fibers_completed, io_events,
    // steal_attempts, steal_successes, per-worker breakdown.
    // Returns empty string when not in serve-async mode.
    ObservabilityPrims::register_stats_impl("orch:metrics", [&ev](const auto&) -> EvalValue {
        // Issue #1147: wire orch_telemetry counters on the real orch path.
        ev.bump_orch_telemetry();
        if (!aura::messaging::g_get_scheduler_metrics) {
            // Not in serve-async mode — return empty list
            return types::make_void();
        }
        auto json = aura::messaging::g_get_scheduler_metrics();
        ev.bump_orch_telemetry_hit();
        if (!json.empty())
            ev.bump_orch_telemetry_savings();
        auto idx = ev.string_heap_.mint(json);
        return types::make_string(idx);
    });
    // ── scheduler:pin — pin current fiber to a specific worker (P2) ─
    // (mutate :scheduler-pin worker-id) → Pins the current fiber to the given
    // worker thread for cache-aware scheduling. The fiber will always
    // run on that worker (won't be stolen). Returns #t on success, #f
    // when not in serve-async mode or invalid worker ID.
    // worker-id: 0..N-1 where N = number of workers.
    ev.primitives().add_hidden("mw:scheduler-pin",
                               [&ev](std::span<const EvalValue> a) -> EvalValue {
                                   if (a.empty() || !is_int(a[0]))
                                       return make_bool(false);
                                   auto wid = static_cast<int>(as_int(a[0]));
                                   if (wid < 0)
                                       return make_bool(false);
                                   // Issue #5508: an id past the worker count
                                   // must be #f; the next fiber:spawn inherits
                                   // the affinity and would index workers_.
                                   if (aura::messaging::g_fiber_worker_count > 0 &&
                                       wid >= aura::messaging::g_fiber_worker_count)
                                       return make_bool(false);
                                   if (aura::messaging::g_fiber_set_affinity) {
                                       aura::messaging::g_fiber_set_affinity(wid);
                                       return make_bool(true);
                                   }
                                   return make_bool(false);
                               });
    // (orch:reset-metrics) is retired: the namespace cleanup that closed the
    // v0.2.1 primitive alias window unregistered every non-kernel orch: name,
    // and no replacement was added. Scheduler metrics are reset in-process via
    // Metrics::reset() (src/serve/metrics.h); the observable Aura surface is
    // (stats:get "orch:metrics"), which this registration block still wires.
}
namespace {
    // Issue #6053: fiber-aware mutex/condition primitives. They sit beside the
    // channel park/wake machinery and park the calling FIBER (never a worker).
    struct FiberMutexState {
        std::mutex m;
        std::condition_variable cv;
        bool locked = false;
        std::uint64_t owner = 0;
        std::deque<std::pair<std::uint64_t, aura::serve::Fiber*>> waiters;
    };
    struct FiberCondWaiter {
        aura::serve::Fiber* fiber = nullptr;
        bool notified = false;
    };
    struct FiberCondState {
        std::mutex m;
        std::condition_variable cv;
        std::deque<std::shared_ptr<FiberCondWaiter>> waiters;
    };
    constexpr std::int64_t kSyncIdBase = std::int64_t{1} << 41;
    std::mutex g_sync_registry_mtx;
    std::unordered_map<std::int64_t, std::shared_ptr<FiberMutexState>> g_sync_mutexes;
    std::unordered_map<std::int64_t, std::shared_ptr<FiberCondState>> g_sync_conds;
    std::atomic<std::int64_t> g_sync_seq{1};
    [[nodiscard]] std::uint64_t sync_owner_token() {
        if (auto* f = aura::serve::g_current_fiber)
            return (static_cast<std::uint64_t>(f->id()) << 1) | 1u;
        const auto h =
            static_cast<std::uint64_t>(std::hash<std::thread::id>{}(std::this_thread::get_id()));
        return (h << 1) == 0 ? 2u : (h << 1);
    }
    void fiber_sync_wake(aura::serve::Fiber* f) {
        if (!f || f->is_done())
            return;
        if (f->state() == aura::serve::FiberState::Waiting)
            f->set_state(aura::serve::FiberState::Ready);
        const int evfd = f->eventfd();
        if (evfd >= 0) {
            const std::uint64_t one = 1;
            (void)::write(evfd, &one, sizeof(one));
        }
    }
    void remove_mutex_waiter(FiberMutexState& m, std::uint64_t token, aura::serve::Fiber* fiber) {
        for (auto it = m.waiters.begin(); it != m.waiters.end();) {
            if (it->first == token && it->second == fiber)
                it = m.waiters.erase(it);
            else
                ++it;
        }
    }
    [[nodiscard]] std::shared_ptr<FiberMutexState> lookup_mutex(std::int64_t id) {
        std::scoped_lock lock(g_sync_registry_mtx);
        if (auto it = g_sync_mutexes.find(id); it != g_sync_mutexes.end())
            return it->second;
        return nullptr;
    }
    [[nodiscard]] std::shared_ptr<FiberCondState> lookup_cond(std::int64_t id) {
        std::scoped_lock lock(g_sync_registry_mtx);
        if (auto it = g_sync_conds.find(id); it != g_sync_conds.end())
            return it->second;
        return nullptr;
    }
    // Acquire m for token. Returns 0 acquired, 1 timeout, 2 cancelled.
    int acquire_fiber_mutex(Evaluator& ev, FiberMutexState& m, std::uint64_t token,
                            aura::serve::Fiber* fiber,
                            std::optional<std::chrono::steady_clock::time_point> deadline,
                            bool check_cancel) {
        for (;;) {
            if (check_cancel && fiber && fiber_cancel_take(static_cast<std::int64_t>(fiber->id())))
                return 2;
            std::unique_lock lock(m.m);
            if (!m.locked) {
                m.locked = true;
                m.owner = token;
                return 0;
            }
            if (deadline && std::chrono::steady_clock::now() >= *deadline)
                return 1;
            if (!fiber || !channel_can_park_fiber()) {
                if (check_cancel && !channel_can_park_fiber())
                    (void)aura_mutation_hold_release_before_block();
                TwPlainPark park_a;
                while (m.locked) {
                    if (check_cancel && fiber &&
                        fiber_cancel_take(static_cast<std::int64_t>(fiber->id())))
                        return 2;
                    if (deadline) {
                        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                            *deadline - std::chrono::steady_clock::now());
                        if (left <= std::chrono::milliseconds::zero())
                            return 1;
                        m.cv.wait_for(
                            lock, std::min(left, std::chrono::milliseconds(::aura::scale::kFifty)));
                    } else {
                        m.cv.wait_for(lock, std::chrono::milliseconds(::aura::scale::kFifty));
                    }
                }
                continue;
            }
            m.waiters.emplace_back(token, fiber);
            lock.unlock();
            int park_ms = 0;
            if (deadline) {
                const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                    *deadline - std::chrono::steady_clock::now());
                if (left <= std::chrono::milliseconds::zero()) {
                    lock.lock();
                    remove_mutex_waiter(m, token, fiber);
                    return 1;
                }
                park_ms = static_cast<int>(std::max<std::int64_t>(1, left.count()));
            }
            channel_park_fiber(fiber, park_ms);
            lock.lock();
            remove_mutex_waiter(m, token, fiber);
        }
    }
    void release_fiber_mutex(FiberMutexState& m, std::uint64_t token, bool wake_waiter) {
        aura::serve::Fiber* wake = nullptr;
        {
            std::scoped_lock lock(m.m);
            if (!m.locked || m.owner != token)
                return;
            m.locked = false;
            m.owner = 0;
            if (wake_waiter && !m.waiters.empty()) {
                wake = m.waiters.front().second;
                m.waiters.pop_front();
            }
            m.cv.notify_one();
        }
        if (wake)
            fiber_sync_wake(wake);
    }
} // namespace
void RegSplitParts::register_messaging_channel_primitives(PrimRegistrar add, Evaluator& ev,
                                                          const MessagingChannelCodec& codec) {
    const auto& channel_encode = codec.channel_encode;
    const auto& channel_recv_value = codec.channel_recv_value;
    // (channel:create [buffer-size]) — Create a new channel
    // Returns channel-id (fixnum) or error.
    // buffer-size defaults to 0 (rendezvous/synchronous).
    add("channel:create", [&ev](std::span<const EvalValue> a) -> EvalValue {
        std::size_t buf = 0;
        if (!a.empty() && is_int(a[0])) {
            auto v = as_int(a[0]);
            if (v < 0)
                return make_bool(false);
            buf = static_cast<std::size_t>(v);
        }
        // The deleter drops the queue memo while ch.mtx is held, so a
        // recycled address cannot replay a previous channel's nested ids.
        auto ch = std::shared_ptr<Evaluator::Channel>(new Evaluator::Channel(),
                                                      [](Evaluator::Channel* p) {
                                                          if (p) {
                                                              std::scoped_lock qlk(p->mtx);
                                                              aura_channel_queue_memo_erase(p);
                                                          }
                                                          delete p;
                                                      });
        ch->buffer_size = buf;
        std::scoped_lock lk(ev.channels_mtx_);
        // Issue #4854: recycle a slot released by channel:close instead of
        // growing channels_ forever. LIFO keeps the hot create path O(1).
        std::size_t id = 0;
        if (!ev.channels_free_.empty()) {
            id = ev.channels_free_.back();
            ev.channels_free_.pop_back();
            if (id >= ev.channels_.size())
                ev.channels_.resize(id + 1);
            ev.channels_[id] = ch;
        } else {
            id = ev.channels_.size();
            ev.channels_.push_back(ch);
        }
        // Issue #4854: tag the slot so a GC mark can distinguish a live
        // channel handle from an ordinary fixnum (see channel_id.hh).
        return make_int(channel_id::encode(id));
    });
    // (channel:send channel-id msg) — Send a message to a channel
    // Returns #t on success, #f if channel does not exist / closed.
    // Blocks if buffer full (buffered) or until a recv is posted (rendezvous).
    // Issue #2483: buffer_size==0 must NOT short-circuit the wait predicate
    // (that made send non-blocking and let the queue grow unboundedly).
    add("channel:send", [&ev, channel_encode](std::span<const EvalValue> a) -> EvalValue {
        if (a.size() < 2 || !is_int(a[0]))
            return make_bool(false);
        // Issue #5714: write barrier — promote values escaping across channels.
        if ((aura_gc_barrier_load() & kAuraGcBarrierArena) != 0 &&
            aura::req_arena::current_frame() != nullptr)
            ev.arena_promote_value(a[1], "channel-send");
        // Issue #4494: a non-string used to return #f silently, so the
        // paired channel:recv blocked forever.
        // Issue #4744: an IMMEDIATE payload (number / boolean / void /
        // unspecified / symbol) is now delivered instead of rejected — the
        // number case was the reported deadlock. A Ref payload (pair,
        // closure, vector, hash, ...) still cannot cross a body boundary
        // (its index names the sender's heap), so it is rejected LOUDLY with
        // the offending kind named instead of being dropped on the floor.
        ChannelMessage msg;
        if (is_string(a[1])) {
            msg.kind = ChannelMessage::Kind::kString;
            msg.text = ev.string_at(as_string_idx(a[1])); // copy before wait
        } else if (!channel_message_from_immediate(a[1], msg)) {
            // Issue #4763: a list / vector / hash is deep-copied; a closure
            // (at any depth) is still rejected loudly.
            std::string why;
            std::string bytes;
            if (is_closure(a[1]) || !channel_encode(a[1], bytes, why))
                return make_primitive_error(
                    ev.string_heap_, ev.error_values_,
                    std::string("channel:send: unsupported payload type (") +
                        (why.empty() ? std::string(channel_payload_kind_name(a[1])) : why) +
                        "); send a string, an immediate value (number, boolean, void), or a "
                        "list/vector/hash of those",
                    ev.primitive_error_counter_ptr());
            msg.kind = kChannelDatumKind4763;
            msg.text = std::move(bytes);
        }
        std::size_t ch_id = 0;
        if (!channel_id::decode(as_int(a[0]), ch_id))
            return make_bool(false);
        // Issue #2483: release channels_mtx_ before blocking — holding it
        // across cv.wait deadlocks concurrent channel:recv on the same
        // Evaluator (recv needs the global map lock to look up the channel).
        std::shared_ptr<Evaluator::Channel> ch_ptr;
        {
            std::scoped_lock lk(ev.channels_mtx_);
            if (ch_id >= ev.channels_.size() || !ev.channels_[ch_id])
                return make_bool(false);
            ch_ptr = ev.channels_[ch_id];
        }
        auto& ch = *ch_ptr;
        // Issue #4700: under the fiber scheduler the send must park the
        // FIBER, not the worker thread. The condvar wait below freezes the
        // whole worker, so a peer fiber on that worker (the receiver) could
        // never run → deadlock. Park cooperatively instead.
        aura::serve::Fiber* fiber = aura::serve::g_current_fiber;
        if (!channel_can_park_fiber())
            (void)aura_mutation_hold_release_before_block();
        if (fiber && channel_can_park_fiber()) {
            aura::perf_obs::FiberBlockScope block_scope_a(aura::perf_obs::BlockCategory::Channel,
                                                          "channel:send");
            ChannelView view{
                &ch, ch.mtx, ch.cv, ch.queue, ch.buffer_size, ch.waiting_receivers, ch.closed};
            bool cancelled = false;
            const bool sent = channel_send_cooperative(view, std::move(msg), fiber, &cancelled);
            if (cancelled)
                return fiber_cancel_condition_value(ev, ev.string_heap_, ev.error_values_,
                                                    ev.primitive_error_counter_ptr());
            return make_bool(sent);
        }
        aura::perf_obs::FiberBlockScope block_scope_a(aura::perf_obs::BlockCategory::Channel,
                                                      "channel:send");
        TwPlainPark park_a; // Issue #5274: certified park across the wait
        std::unique_lock ul(ch.mtx);
        ch.cv.wait(ul, [&]() {
            if (ch.closed)
                return true;
            // Buffered: wait for free slot (size never exceeds buffer_size).
            if (ch.buffer_size > 0)
                return ch.queue.size() < ch.buffer_size;
            // Rendezvous (buffer_size==0): wait until a recv is posted and
            // the handoff slot is free (at most one in-flight message).
            return ch.waiting_receivers > 0 && ch.queue.empty();
        });
        if (ch.closed)
            return make_bool(false);
        ch.queue.push_back(std::move(msg));
        aura_channel_note_queue_mutated(&ch);
        ul.unlock();
        ch.cv.notify_all();
        return make_bool(true);
    });
    // (channel:recv channel-id [timeout-ms]) — Receive a message from a
    // channel. Without the timeout it blocks until a message is available
    // and returns the empty string when the channel is closed. With a
    // timeout it returns #f when the deadline passes first (#5921): a long
    // wait must not pin the scheduler worker when the caller went through
    // the host (non-parkable) wait.
    add("channel:recv", [&ev, channel_recv_value](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty() || !is_int(a[0]))
            return make_string(0);
        std::optional<std::int64_t> timeout_ms;
        if (a.size() >= 2) {
            if (!is_int(a[1]) || as_int(a[1]) < 0 ||
                as_int(a[1]) > ::aura::scale::kMaxChannelRecvTimeoutMs)
                return make_primitive_error(
                    ev.string_heap_, ev.error_values_,
                    "channel:recv: timeout must be an integer in 0..86400000 ms",
                    ev.primitive_error_counter_ptr());
            timeout_ms = as_int(a[1]);
        }
        std::size_t ch_id = 0;
        if (!channel_id::decode(as_int(a[0]), ch_id))
            return make_string(0);
        std::shared_ptr<Evaluator::Channel> ch_ptr;
        {
            std::scoped_lock lk(ev.channels_mtx_);
            if (ch_id >= ev.channels_.size() || !ev.channels_[ch_id])
                return make_string(0);
            ch_ptr = ev.channels_[ch_id];
        }
        auto& ch = *ch_ptr;
        // Issue #4700: under the fiber scheduler the receive must park the
        // FIBER, not the worker thread. The condvar wait below freezes the
        // whole worker, so a peer fiber on that worker (the sender) could
        // never run → deadlock. Park cooperatively instead.
        aura::serve::Fiber* fiber = aura::serve::g_current_fiber;
        if (!channel_can_park_fiber())
            (void)aura_mutation_hold_release_before_block();
        if (fiber && channel_can_park_fiber()) {
            aura::perf_obs::FiberBlockScope block_scope_a(aura::perf_obs::BlockCategory::Channel,
                                                          "channel:recv");
            ChannelView view{
                &ch, ch.mtx, ch.cv, ch.queue, ch.buffer_size, ch.waiting_receivers, ch.closed};
            bool cancelled = false;
            bool timed_out = false;
            auto msg = channel_recv_cooperative(view, fiber, &cancelled, timeout_ms, &timed_out);
            if (cancelled)
                return fiber_cancel_condition_value(ev, ev.string_heap_, ev.error_values_,
                                                    ev.primitive_error_counter_ptr());
            if (timed_out)
                return make_bool(false);
            if (!msg)
                return make_string(0); // channel closed
            // Issue #4744: an immediate payload is returned as itself.
            return channel_recv_value(std::move(*msg));
        }
        // Issue #5274: certifiably parked for the wait only. The bracket
        // promises this segment is stable (no EvalValue traffic). Decoding
        // the payload mints pairs, strings and hashes; doing that while still
        // parked let a sibling sweep cross-mark this body in the middle of
        // the decode (#5294).
        ChannelMessage msg;
        bool got_msg = false;
        bool timed_out = false;
        {
            aura::perf_obs::FiberBlockScope block_scope_a(aura::perf_obs::BlockCategory::Channel,
                                                          "channel:recv");
            TwPlainPark park_a;
            std::unique_lock ul(ch.mtx);
            // Issue #2483: announce waiting receiver so rendezvous send can proceed.
            ++ch.waiting_receivers;
            ch.cv.notify_all();
            // Issue #4840: this thread-backend wait is a cancellation safepoint.
            // (fiber:cancel f) only sets the pending flag and wakes the join cv,
            // so a raw cv.wait here parked the body forever and the following
            // fiber:join hung. Poll at the same 50ms cadence as fiber:join.
            // Issue #5921: the timeout is folded into that polling cadence, so
            // a bounded recv also wakes at its deadline.
            const auto deadline = timeout_ms ? std::optional(std::chrono::steady_clock::now() +
                                                             std::chrono::milliseconds(*timeout_ms))
                                             : std::nullopt;
            while (!(ch.closed || !ch.queue.empty())) {
                if (fiber_cancel_take(current_fiber_body_id())) {
                    --ch.waiting_receivers;
                    ul.unlock();
                    ch.cv.notify_all();
                    return fiber_cancel_condition_value(ev, ev.string_heap_, ev.error_values_,
                                                        ev.primitive_error_counter_ptr());
                }
                // Issue #5925: a due reclaim polled at the 50 ms cancellation
                // cadence lets a fast 32-fiber burst add tens of MB between
                // cycles. The waiter is idle on the channel anyway; poll the
                // collector every 10 ms while it is due. An idle server keeps
                // the 50 ms slice (nothing due).
                auto wait_ms = std::chrono::milliseconds(
                    ev.tw_blocked_wait_reclaim_due() ? 10 : ::aura::scale::kFifty);
                if (deadline) {
                    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                        *deadline - std::chrono::steady_clock::now());
                    if (left <= std::chrono::milliseconds::zero()) {
                        timed_out = true;
                        break;
                    }
                    wait_ms = std::min(wait_ms, left);
                }
                ch.cv.wait_for(ul, wait_ms);
                // Issue #5925: the plain receiver is the idle waiter a
                // long-lived server's bodies defer collection to (#4758).
                // Without this the receive sat parked for the whole stream
                // while sibling bodies stayed uncertified and every slice
                // stood down; the heap only shrank after the joins. Step out
                // of the park between slices and take the due cycle, like
                // fiber:join and (ms:int).
                if (!(ch.closed || !ch.queue.empty()) && ev.tw_blocked_wait_reclaim_due()) {
                    ul.unlock();
                    park_a.unpark();
                    ev.reclaim_tw_at_blocked_wait();
                    park_a.repark();
                    ul.lock();
                }
            }
            --ch.waiting_receivers;
            if (!ch.queue.empty()) {
                msg = std::move(ch.queue.front());
                ch.queue.pop_front();
                aura_channel_note_queue_mutated(&ch);
                got_msg = true;
            }
            ul.unlock();
            ch.cv.notify_all();
        }
        if (!got_msg)
            return timed_out ? make_bool(false) : make_string(0);
        // Issue #4744: an immediate payload is returned as itself.
        return channel_recv_value(std::move(msg));
    });
    // (channel:try-recv channel-id) — Non-blocking receive.
    // A queued message is returned as itself, including a queued empty
    // string. No message (empty queue, closed channel, bad id) is #f
    // (#5161), so (if (channel:try-recv c) ...) does not treat "nothing
    // waiting" as a message. Blocking channel:recv still returns "" when
    // the channel is closed.
    add("channel:try-recv", [&ev, channel_recv_value](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty() || !is_int(a[0]))
            return make_bool(false);
        std::size_t ch_id = 0;
        if (!channel_id::decode(as_int(a[0]), ch_id))
            return make_bool(false);
        std::shared_ptr<Evaluator::Channel> ch_ptr;
        {
            std::scoped_lock lk(ev.channels_mtx_);
            if (ch_id >= ev.channels_.size() || !ev.channels_[ch_id])
                return make_bool(false);
            ch_ptr = ev.channels_[ch_id];
        }
        auto& ch = *ch_ptr;
        std::unique_lock ul(ch.mtx);
        if (ch.queue.empty())
            return make_bool(false);
        auto msg = std::move(ch.queue.front());
        ch.queue.pop_front();
        aura_channel_note_queue_mutated(&ch);
        ul.unlock();
        ch.cv.notify_all(); // wake blocked senders (full buffer / next rendezvous)
        // Issue #4700: wake a parked fiber sender — the buffer slot is free.
        channel_wake_waiters(&ch, /*sender=*/true);
        // Issue #4744: an immediate payload is returned as itself.
        return channel_recv_value(std::move(msg));
    });
    // (channel:close channel-id) — Close a channel
    // Wakes all waiters; subsequent recv returns empty string.
    add("channel:close", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty() || !is_int(a[0]))
            return make_bool(false);
        std::size_t ch_id = 0;
        if (!channel_id::decode(as_int(a[0]), ch_id))
            return make_bool(false);
        std::shared_ptr<Evaluator::Channel> ch_ptr;
        {
            std::scoped_lock lk(ev.channels_mtx_);
            if (ch_id >= ev.channels_.size())
                return make_bool(false);
            // Issue #4854: a released slot is a closed id — closing it
            // again stays idempotent (#t), matching the pre-recycle face.
            if (!ev.channels_[ch_id])
                return make_bool(true);
            ch_ptr = ev.channels_[ch_id];
        }
        auto& ch = *ch_ptr;
        {
            std::scoped_lock ul(ch.mtx);
            ch.closed = true;
        }
        ch.cv.notify_all();
        // Issue #4700: wake parked fiber waiters (receivers and senders) so
        // they observe the closed channel instead of parking forever.
        channel_wake_waiters(&ch, /*sender=*/false);
        channel_wake_waiters(&ch, /*sender=*/true);
        // Issue #4854: settle the slot. Waiters above hold their own
        // shared_ptr, so dropping the registry reference does not free the
        // object under them; the queue goes with the last reference.
        // channel:send/recv on the released id keep today's closed values
        // (nullptr slot → #f / empty string). The id returns to the
        // recycle list for the next channel:create.
        {
            std::scoped_lock lk(ev.channels_mtx_);
            if (ch_id < ev.channels_.size() && ev.channels_[ch_id] == ch_ptr) {
                ev.channels_[ch_id].reset();
                ev.channels_free_.push_back(ch_id);
            }
        }
        return make_bool(true);
    });
    auto sync_err = [&ev](std::string msg) -> EvalValue {
        return make_primitive_error(ev.string_heap_, ev.error_values_, std::move(msg),
                                    ev.primitive_error_counter_ptr());
    };
    auto mutex_arg = [](std::span<const EvalValue> a, const char* prim) -> std::int64_t {
        if (a.empty() || !is_int(a[0])) {
            (void)prim;
            return -1;
        }
        const auto id = as_int(a[0]);
        return id >= kSyncIdBase ? id : -1;
    };
    auto parse_timeout = [](std::span<const EvalValue> a, std::size_t idx, const char* prim)
        -> std::optional<std::optional<std::chrono::steady_clock::time_point>> {
        if (a.size() <= idx)
            return std::make_optional(std::optional<std::chrono::steady_clock::time_point>{});
        if (!is_int(a[idx]) || as_int(a[idx]) < 0 ||
            as_int(a[idx]) > ::aura::scale::kMaxChannelRecvTimeoutMs) {
            (void)prim;
            return std::nullopt;
        }
        return std::make_optional(std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(as_int(a[idx])));
    };
    add("mutex:make", [](std::span<const EvalValue>) -> EvalValue {
        auto state = std::make_shared<FiberMutexState>();
        const auto id = kSyncIdBase + g_sync_seq.fetch_add(1, std::memory_order_relaxed);
        {
            std::scoped_lock lock(g_sync_registry_mtx);
            g_sync_mutexes.emplace(id, std::move(state));
        }
        return make_int(id);
    });
    add("mutex:try-lock!", [&ev, sync_err, mutex_arg](std::span<const EvalValue> a) -> EvalValue {
        const auto id = mutex_arg(a, "mutex:try-lock!");
        if (id < 0)
            return sync_err("mutex:try-lock!: expected a mutex");
        auto m = lookup_mutex(id);
        if (!m)
            return sync_err("mutex:try-lock!: invalid mutex");
        const auto token = sync_owner_token();
        std::scoped_lock lock(m->m);
        if (m->locked)
            return make_bool(false);
        m->locked = true;
        m->owner = token;
        return make_bool(true);
    });
    add("mutex:lock!",
        [&ev, sync_err, mutex_arg, parse_timeout](std::span<const EvalValue> a) -> EvalValue {
            const auto id = mutex_arg(a, "mutex:lock!");
            if (id < 0)
                return sync_err("mutex:lock!: expected a mutex");
            auto m = lookup_mutex(id);
            if (!m)
                return sync_err("mutex:lock!: invalid mutex");
            const auto timeout = parse_timeout(a, 1, "mutex:lock!");
            if (!timeout)
                return sync_err("mutex:lock!: timeout must be an integer in 0..86400000 ms");
            auto* fiber = aura::serve::g_current_fiber;
            if (!channel_can_park_fiber())
                (void)aura_mutation_hold_release_before_block();
            const auto token = sync_owner_token();
            const int r = acquire_fiber_mutex(ev, *m, token, fiber, *timeout, true);
            if (r == 0)
                return make_bool(true);
            if (r == 2)
                return fiber_cancel_condition_value(ev, ev.string_heap_, ev.error_values_,
                                                    ev.primitive_error_counter_ptr());
            return make_bool(false);
        });
    add("mutex:unlock!", [sync_err, mutex_arg](std::span<const EvalValue> a) -> EvalValue {
        const auto id = mutex_arg(a, "mutex:unlock!");
        if (id < 0)
            return sync_err("mutex:unlock!: expected a mutex");
        auto m = lookup_mutex(id);
        if (!m)
            return sync_err("mutex:unlock!: invalid mutex");
        const auto token = sync_owner_token();
        {
            std::scoped_lock lock(m->m);
            if (!m->locked || m->owner != token)
                return sync_err("mutex:unlock!: mutex is not owned by the calling fiber");
        }
        release_fiber_mutex(*m, token, true);
        return make_bool(true);
    });
    add("cond:make", [](std::span<const EvalValue>) -> EvalValue {
        auto state = std::make_shared<FiberCondState>();
        const auto id = kSyncIdBase + g_sync_seq.fetch_add(1, std::memory_order_relaxed);
        {
            std::scoped_lock lock(g_sync_registry_mtx);
            g_sync_conds.emplace(id, std::move(state));
        }
        return make_int(id);
    });
    add("cond:notify!", [](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty() || !is_int(a[0]))
            return make_bool(false);
        const auto id = as_int(a[0]);
        auto c = lookup_cond(id);
        if (!c)
            return make_bool(false);
        std::int64_t count = 1;
        if (a.size() >= 2 && is_int(a[1]))
            count = as_int(a[1]);
        std::vector<aura::serve::Fiber*> wake;
        {
            std::scoped_lock lock(c->m);
            if (count < 0)
                count = static_cast<std::int64_t>(c->waiters.size());
            while (count-- > 0 && !c->waiters.empty()) {
                auto w = c->waiters.front();
                c->waiters.pop_front();
                if (!w->notified) {
                    w->notified = true;
                    if (w->fiber)
                        wake.push_back(w->fiber);
                }
            }
            c->cv.notify_all();
        }
        for (auto* f : wake)
            fiber_sync_wake(f);
        return make_bool(true);
    });
    add("cond:wait!",
        [&ev, sync_err, mutex_arg, parse_timeout](std::span<const EvalValue> a) -> EvalValue {
            if (a.size() < 2 || !is_int(a[0]) || !is_int(a[1]))
                return sync_err("cond:wait!: expected (cond:wait! cond mutex [timeout-ms])");
            auto c = lookup_cond(as_int(a[0]));
            const auto mid = mutex_arg(std::span<const EvalValue>{a.data() + 1, 1}, "cond:wait!");
            auto m = mid >= 0 ? lookup_mutex(mid) : nullptr;
            if (!c || !m)
                return sync_err("cond:wait!: invalid cond or mutex");
            const auto timeout = parse_timeout(a, 2, "cond:wait!");
            if (!timeout)
                return sync_err("cond:wait!: timeout must be an integer in 0..86400000 ms");
            auto* fiber = aura::serve::g_current_fiber;
            const auto token = sync_owner_token();
            {
                std::scoped_lock lock(m->m);
                if (!m->locked || m->owner != token)
                    return sync_err("cond:wait!: mutex is not owned by the calling fiber");
            }
            auto waiter = std::make_shared<FiberCondWaiter>();
            waiter->fiber = fiber;
            {
                std::scoped_lock lock(c->m);
                c->waiters.push_back(waiter);
            }
            release_fiber_mutex(*m, token, true);
            int reason = 0; // 0 notified, 1 timeout, 2 cancelled
            for (;;) {
                {
                    std::scoped_lock lock(c->m);
                    if (waiter->notified) {
                        reason = 0;
                        break;
                    }
                }
                if (fiber && fiber_cancel_take(static_cast<std::int64_t>(fiber->id()))) {
                    reason = 2;
                    break;
                }
                if (timeout && *timeout && std::chrono::steady_clock::now() >= **timeout) {
                    reason = 1;
                    break;
                }
                if (fiber && channel_can_park_fiber()) {
                    int park_ms = 0;
                    if (timeout && *timeout) {
                        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                            **timeout - std::chrono::steady_clock::now());
                        if (left <= std::chrono::milliseconds::zero()) {
                            reason = 1;
                            break;
                        }
                        park_ms = static_cast<int>(std::max<std::int64_t>(1, left.count()));
                    }
                    channel_park_fiber(fiber, park_ms);
                } else {
                    std::unique_lock lock(c->m);
                    TwPlainPark park_a;
                    while (!waiter->notified) {
                        if (fiber && fiber_cancel_take(static_cast<std::int64_t>(fiber->id()))) {
                            reason = 2;
                            break;
                        }
                        if (timeout && *timeout) {
                            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                                **timeout - std::chrono::steady_clock::now());
                            if (left <= std::chrono::milliseconds::zero()) {
                                reason = 1;
                                break;
                            }
                            c->cv.wait_for(lock, std::min(left, std::chrono::milliseconds(
                                                                    ::aura::scale::kFifty)));
                        } else {
                            c->cv.wait_for(lock, std::chrono::milliseconds(::aura::scale::kFifty));
                        }
                    }
                    if (waiter->notified)
                        reason = 0;
                }
            }
            {
                std::scoped_lock lock(c->m);
                for (auto it = c->waiters.begin(); it != c->waiters.end();) {
                    if (it->get() == waiter.get())
                        it = c->waiters.erase(it);
                    else
                        ++it;
                }
            }
            // Reacquire the mutex before returning, as condvar wait requires.
            const int reacquired = acquire_fiber_mutex(ev, *m, token, fiber, std::nullopt, false);
            if (reacquired != 0)
                return sync_err("cond:wait!: failed to reacquire mutex");
            if (reason == 2)
                return fiber_cancel_condition_value(ev, ev.string_heap_, ev.error_values_,
                                                    ev.primitive_error_counter_ptr());
            return make_bool(reason == 0);
        });
}
void RegSplitParts::register_messaging_agent_list_primitive(PrimRegistrar add, Evaluator& ev) {
    // (_agent:list) — List all active agent sessions (internal primitive)
    // Called by the Aura-level agent:list wrapper.
    add("_agent:list", [&ev](const auto&) -> EvalValue {
        EvalValue result = make_void();
        if (!aura::messaging::g_session_list || !(*aura::messaging::g_session_list))
            return result;
        auto names = (*aura::messaging::g_session_list)();
        for (auto it = names.rbegin(); it != names.rend(); ++it) {
            auto sidx = ev.string_heap_.mint(*it);
            auto pid = ev.pairs_.size();
            ev.pairs_.push_back({make_string(sidx), result});
            result = make_pair(pid);
        }
        return result;
    });
}
void register_messaging_primitives(PrimRegistrar add, Evaluator& ev) {
    const auto codec = RegSplitParts::messaging_channel_codec(ev);
    // Issue #4710: install the fiber:join result-root provider so the
    // evaluator's reclaims (tree-walker + file-mode) mark the values of
    // finished-but-unjoined fibers. Registration is idempotent (first
    // install wins) and process-global, like the registry itself: a
    // serve session's later Evaluators reuse it.
    fiber_result_roots::install(&collect_fiber_result_roots);
    // Issue #4053: ensure denseness body unlock hooks are live for http-post
    // (module static ctor alone is not reliable across Soft --serve-async).
    wire_denseness_body_lock_hooks();
    RegSplitParts::register_messaging_core_primitives(add, ev);
    RegSplitParts::register_messaging_mailbox_stats_primitive(ev);
    RegSplitParts::register_messaging_parallel_orch_stats_primitive(ev);
    RegSplitParts::register_messaging_fiber_spawn_primitive(add, ev);
    RegSplitParts::register_messaging_fiber_lifecycle_primitives(add, ev);
    RegSplitParts::register_messaging_fiber_join_primitive(add, ev);
    RegSplitParts::register_messaging_scheduler_primitives(add, ev);
    RegSplitParts::register_messaging_channel_primitives(add, ev, codec);
    RegSplitParts::register_messaging_agent_list_primitive(add, ev);
}
} // namespace aura::compiler::primitives_detail
namespace aura::compiler {
namespace {
    // The status a CLI run decided on, -1 while none is pending (process_exit.hh).
    // Function-local: it is read while other statics may already be destroyed.
    std::atomic<int>& process_exit_status() noexcept {
        static std::atomic<int> pending{-1};
        return pending;
    }
} // namespace
extern "C" void aura_note_process_exit(int code) noexcept {
    process_exit_status().store(code, std::memory_order_release);
}
extern "C" int aura_pending_process_exit() noexcept {
    return process_exit_status().load(std::memory_order_acquire);
}
// Issue #3394: join this Evaluator's outstanding thread-fiber workers
// before ~Evaluator proceeds to arena/workspace teardown (the fiber:spawn
// fallback captured `this` by reference). Bounded + best-effort, same
// contract as cleanup_orch_agents (#2078): a stuck body (not ready after
// the 2s wait) is detached + WARN + counted so a misbehaving fiber body
// cannot stall Evaluator teardown.
void Evaluator::drain_thread_fibers() noexcept {
    // Registry state from the primitives_detail anonymous namespace.
    using primitives_detail::fiber_cancel_request;
    using primitives_detail::forget_unjoined_fiber_results;
    using primitives_detail::g_thread_fiber_dtor_abandon_total;
    using primitives_detail::g_thread_fiber_dtor_join_total;
    using primitives_detail::reap_exited_thread_fibers;
    using primitives_detail::s_fiber_results;
    using primitives_detail::s_fiber_results_cv;
    using primitives_detail::s_fiber_results_mtx;
    using primitives_detail::s_thread_fiber_threads;
    using primitives_detail::s_thread_fiber_threads_mtx;
    try {
        // Issue #5446: threads whose body already exited join at once; only
        // live bodies reach the bounded wait below.
        reap_exited_thread_fibers(*this);
        std::vector<std::pair<std::int64_t, std::thread>> mine;
        {
            std::scoped_lock<std::mutex> lock(s_thread_fiber_threads_mtx);
            // Exit/destruction must stop the bodies, not just detach them:
            // a detached fiber still touches the evaluator while std::exit
            // tears its static state down. Arm cooperative cancellation for
            // every CLI fiber this evaluator owns; the joined loop below
            // then gets a clean body exit at its next safepoint.
            for (const auto& entry : s_thread_fiber_threads) {
                if (entry.second.first == static_cast<const void*>(this))
                    fiber_cancel_request(entry.first);
            }
            for (auto it = s_thread_fiber_threads.begin(); it != s_thread_fiber_threads.end();) {
                if (it->second.first == static_cast<const void*>(this)) {
                    mine.emplace_back(it->first, std::move(it->second.second));
                    it = s_thread_fiber_threads.erase(it);
                } else {
                    ++it;
                }
            }
        }
        s_fiber_results_cv.notify_all();
        // Issue #5463: one shared budget for the whole drain. Waiting 2s per
        // body made an exit with N stuck fibers take N*2s. Every body gets
        // the same absolute deadline; a still-stuck body is detached when
        // it passes, not after its own private timeout.
        const auto drain_deadline = std::chrono::steady_clock::now() +
                                    std::chrono::milliseconds(::aura::scale::kTwoThousand);
        std::size_t abandoned = 0;
        for (auto& [fid, worker] : mine) {
            // (exit) can run inside a fiber body. Joining self is invalid;
            // detach the caller and let the process exit finish it.
            if (worker.get_id() == std::this_thread::get_id()) {
                worker.detach();
                continue;
            }
            const bool ready = [fid, drain_deadline] {
                std::unique_lock<std::mutex> lock(s_fiber_results_mtx);
                return s_fiber_results_cv.wait_until(lock, drain_deadline, [fid] {
                    auto it = s_fiber_results.find(fid);
                    return it == s_fiber_results.end() || it->second.ready;
                });
            }();
            if (!worker.joinable())
                continue;
            if (ready) {
                worker.join();
                // Issue #5446: nobody can join it any more, and a result is a
                // root into the heaps this teardown is about to free.
                {
                    std::scoped_lock<std::mutex> lock(s_fiber_results_mtx);
                    s_fiber_results.erase(fid);
                }
                g_thread_fiber_dtor_join_total.fetch_add(1, std::memory_order_relaxed);
            } else {
                // Degenerate body (infinite loop / blocked >2s): detach so
                // teardown stays bounded. Residual risk limited to this
                // path, surfaced via WARN + abandon counter.
                ++abandoned;
                g_thread_fiber_dtor_abandon_total.fetch_add(1, std::memory_order_relaxed);
                ::aura::core::eprintln_nothrow(
                    "[fiber:drain] WARN: thread-fiber {} not ready within the "
                    "shared 2000ms drain budget at ~Evaluator; detaching (stuck body?)",
                    fid);
                worker.detach();
            }
        }
        forget_unjoined_fiber_results(static_cast<const void*>(this));
        // Issue #5436: a detached body keeps evaluating against the heaps
        // this teardown is about to free (measured: "double free or
        // corruption", SIGSEGV in std::vector<EvalValue>::push_back). When
        // the process is exiting there is nothing left to tear down: end it
        // now, with the status the run decided on, before anything is freed.
        const int exit_code = aura_pending_process_exit();
        if (abandoned != 0 && exit_code >= 0) {
            std::fflush(nullptr);
            std::_Exit(exit_code);
        }
    } catch (const std::system_error&) {
        // [SILENCE-PRIM-#4936] Best-effort: thread join/detach or cv wait
        // failed — never propagate out of ~Evaluator (noexcept).
    } catch (const std::bad_alloc&) {
        // [SILENCE-PRIM-#4936] Best-effort: registry growth failed — never
        // propagate (noexcept).
    }
}
} // namespace aura::compiler
