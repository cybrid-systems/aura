// evaluator_primitives_agent.cpp — P0 step 18: agent / synthesize / intend / strategy
// aura.compiler.evaluator module partition; registered via evaluator_primitives_registry.cpp.
//
// Issue #2627: auto-evolve-* convenience prims removed; agent:tick is the loop surface.
// Issue #1973: strategy:* (4 names) gated by AURA_ENABLE_STRATEGY in
// register_auto_evolve_primitives; query:strategy-evolution-stats stays on.
// See docs/strategy.md.
// Issue #1974: synthesize:* (4 names) gated by AURA_ENABLE_SYNTHESIZE in
// register_synthesize_primitives. Issue #3175: query:templates is sunk
// (std/synthesize list-templates is empty without the host prim).
// See docs/synthesize.md.
module;
#include "core/scale_constants.hh"
#include "compiler/json_escape.hh"  // #5234: shared RFC 8259 escaper
#include "compiler/tw_plain_park.h" // #5274: certify the host join wait
#include "runtime_shared.h"
#include "messaging_bridge.h" // Issue #4904: EvalMutexWaitLockGuard
// Issue #444: CompilerMetrics is the central observability
// struct; the strategy pheromone counters live there.
// observability_metrics.h is a plain header (not a
// module), so we include it directly here in the module
// preamble (avoids the import-only restriction on .h).
#include "observability_metrics.h"
#include "compiler/value_tags.h" // is_ir_closure_id (#4502)
#include "hash_meta.h"           // FNV constants (#901)
#include "core/gc_hooks.h"
#include "security_capabilities.h"
#include "serve/fiber.h"
#include "serve/scheduler.h"
#include "serve/parallel_orch.h"
// Issue #2078: header-only AgentNameTable definition (see .h for why
// not in evaluator.ixx's global fragment).
#include "compiler/agent_name_table.h"
#include "compiler/handoff_token_stash.hh"
#include "compiler/aot_hot_update_health.hh" // Issue #2543: hot-update health throttle
#include "orch/orch.h"
#include "orch/security_schedule_gate.h" // #2660 make_security_schedule_input_live + admit_security_schedule
#include "compiler/typed_mutation_audit.h" // #2660 typed_audit::production_defaults_active
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <thread>
#include <unordered_map>
#include "core/transparent_string_hash.hh" // C++20 heterogeneous-lookup hash for std::unordered_map<std::string, V>
#include "core/fiber_context.hh" // Issue #4842: per-execution-context body inheritance
#include "core/ownership.hh"     // Issue #4936: NoCopy
// Default ON when the TU is compiled outside the CMake graph (tools/IDE).
#ifndef AURA_ENABLE_SYNTHESIZE
#define AURA_ENABLE_SYNTHESIZE 1
#endif
#ifndef AURA_ENABLE_STRATEGY
#define AURA_ENABLE_STRATEGY 1
#endif
#include "core/runtime_config.hh"
module aura.compiler.evaluator;
import std;
import aura.core.ast;
import aura.compiler.value;
using namespace ::aura::scale;
namespace aura::compiler::primitives_detail {
// Issue #4832: join reports are a public API. Keys named issue-NNNN /
// schema-NNNN and the *-wired self-test sentinels are implementation
// residue: they drift with every issue and made up roughly half of a
// scope-join report. Default join reports keep only stable business
// fields; :debug #t (or :verbose #t) opts back into the diagnostic view.
static bool is_internal_join_marker(std::string_view k) {
    if (k.rfind("issue-", 0) == 0)
        return true;
    if (k.rfind("schema-", 0) == 0)
        return true;
    if (k.size() > 6 && k.compare(k.size() - 6, 6, "-wired") == 0)
        return true;
    return false;
}
static void strip_internal_join_markers(
    std::vector<std::pair<std::string, aura::compiler::types::EvalValue>>& kv, bool debug) {
    if (debug)
        return;
    kv.erase(std::remove_if(kv.begin(), kv.end(),
                            [](const auto& p) { return is_internal_join_marker(p.first); }),
             kv.end());
}
using EvalValue = types::EvalValue;
using PrimRegistrar = std::function_ref<void(std::string, PrimFn)>;
// Issue #3175: diagnostic / low-frequency query: names stay compiled
// but are not registered. SlimSurface scans add() only.
template <typename... Ts> void sink_query_prim(std::string_view name, Ts&&...) {
    (void)name;
}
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
using types::make_keyword;
using types::make_pair;
using types::make_primitive;
using types::make_string;
using types::make_vector;
using types::make_void;
// Issue #1720 helpers as Evaluator members (implemented below namespace).
// Declared in evaluator.ixx.
namespace {
    std::vector<std::pair<std::string, std::string>> g_template_patterns;
    std::vector<std::vector<std::string>> g_template_params;
    // Issue #1713 / #1719: ClosureId live before apply_closure.
    // TW: find_active_closure; JIT: exists && !is_freed. Never call
    // aura_closure_is_freed alone on TW ids (OOR ⇒ "freed").
    bool agent_cid_live(Evaluator& ev, std::uint64_t raw) {
        if (raw == 0)
            return false;
        if (ev.find_active_closure(static_cast<ClosureId>(raw)).has_value())
            return true;
        const auto id = static_cast<std::int64_t>(raw);
        if (aura_closure_exists(id) != 0 && aura_closure_is_freed(id) == 0)
            return true;
        // Issue #4814: a closure minted by the IR interpreter (e.g. a lambda
        // returned by a define from an earlier serve-async request) lives in
        // the interpreter's runtime_closures_, not in closures_ or the JIT
        // table. apply_closure routes a closures_ miss to the IR bridge and
        // fails closed (nullopt -> "apply-failed") when the bridge does not
        // own the id either, so defer to it instead of refusing a live
        // closure as "closure-freed".
        // Issue #4816 follow-up: only an IR-namespace id (kClosureIdHighBit,
        // #4502) can live in runtime_closures_. A tree-walker id that is in
        // neither closures_ nor the JIT table was freed (mutate :closure-free
        // erased it): deferring it to the bridge too reported a freed
        // generator as live and skipped the #1719 freed-during-call count.
        return types::is_ir_closure_id(raw) && static_cast<bool>(ev.closure_bridge());
    }
    // Issue #4813: the serialized parallel-intend eval gate. A task holds it
    // for its whole apply, which may park the task fiber (fiber:join on a
    // nested fiber, fiber:yield). A std::mutex then blocked the next task
    // on the OS thread, so the worker could never run the fiber the holder
    // was waiting for: a batch of two (fiber:join (fiber:spawn ...)) thunks
    // deadlocked serve-async until the batch timeout and the process never
    // exited. This gate yields the waiting fiber instead of blocking the
    // worker, and it carries no thread ownership, so a holder that resumes
    // on another worker may still release it.
    class FiberYieldingGate {
    public:
        bool try_lock() noexcept {
            bool expected = false;
            return held_.compare_exchange_strong(expected, true, std::memory_order_acq_rel,
                                                 std::memory_order_relaxed);
        }
        void lock() {
            while (!try_lock()) {
                if (auto* f = aura::serve::g_current_fiber) {
                    if (f->is_cancel_requested())
                        throw std::runtime_error("cancelled-waiting-for-eval-gate");
                    aura::serve::Fiber::yield();
                } else {
                    std::this_thread::yield();
                }
            }
        }
        void unlock() noexcept { held_.store(false, std::memory_order_release); }

    private:
        std::atomic<bool> held_{false};
    };
    // Issue #4853: the per-Evaluator agent apply gate is held for the WHOLE
    // agent-body lifetime (including the body's wait for its scope
    // children), so a body that waits for the gate must hand the worker
    // thread back instead of blocking on it -- otherwise the body that holds
    // the gate cannot get a worker for its children and the inner
    // scope-join-all starves (the counts come back random / empty). Same
    // shape as the #4813 FiberYieldingGate above.
    void agent_apply_gate_retry() {
        if (auto* f = aura::serve::g_current_fiber) {
            if (f->is_cancel_requested())
                throw std::runtime_error("cancelled-waiting-for-agent-apply-gate");
            // Issue #4853: the wait runs INSIDE the soft orch window (the body
            // entered it before it took the gate), and a yield there is
            // refused (#4721) -- so the wait busy-spun its worker thread and
            // starved the very children the gate holder is waiting for. The
            // wait is a join-shaped wait, so it uses the SAME allowance the
            // join wait uses: an EXPLICIT yield that re-queues the fiber.
            const bool prev = f->join_wait_yield_allowed();
            f->set_join_wait_yield_allowed(true);
            aura::serve::Fiber::yield(aura::serve::YieldReason::Explicit);
            f->set_join_wait_yield_allowed(prev);
        } else {
            std::this_thread::yield();
        }
    }
    void agent_note_closure_freed_tick(Evaluator& ev) {
        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
            m->agent_closure_freed_during_tick.fetch_add(1, std::memory_order_relaxed);
    }
    void agent_note_closure_freed_call(Evaluator& ev) {
        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
            m->agent_closure_freed_during_call.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #1716: thread-local PRNG for synthesize:optimize GA mutations.
    // std::rand() is not thread-safe and races under concurrent fibers.
    // Issue #4267 follow-up: seed deterministically (mt19937 default) so the
    // GA is reproducible. A random_device-seeded GA made synthesize:optimize
    // return a different best candidate/score on every run for identical
    // input; run_optimize_score_4267 AC1 compares the maxima of two
    // independently searched opposite :fitness expressions (A - B >= 26) and
    // therefore flaked ~30% of runs. The thread_local engine still satisfies
    // #1716 (no std::rand; race-free per fiber).
    std::mt19937& agent_prng() {
        thread_local std::mt19937 rng{5489u};
        return rng;
    }
    unsigned agent_rand_below(unsigned n) {
        if (n == 0)
            return 0;
        return std::uniform_int_distribution<unsigned>(0, n - 1)(agent_prng());
    }
    double agent_rand_unit() {
        return std::uniform_real_distribution<double>(0.0, 1.0)(agent_prng());
    }
    // Issue #3089 / #3729: tokens live on Evaluator::handoff_tokens_
    // (bounded). Process g_handoff_token_stash is hash→Evaluator* routing
    // (handoff_token_stash.hh), not AgentRegistry. Name kept for
    // #3148/#3273 linters. new_handoff_token_hash stays file-scope.
    std::string new_handoff_token_hash() {
        return aura::compiler::make_handoff_token_hash();
    }
    std::string handoff_stash_put(Evaluator& ev, aura::orch::HandoffToken tok) {
        if (!ev.handoff_tokens_)
            return {};
        auto r = ev.handoff_tokens_->insert(std::move(tok));
        if (!r.evicted.empty())
            aura::compiler::g_handoff_token_stash.unroute(r.evicted);
        aura::compiler::g_handoff_token_stash.route(r.hash, &ev);
        return r.hash;
    }
    Evaluator* handoff_stash_src(const std::string& hash) {
        return static_cast<Evaluator*>(aura::compiler::g_handoff_token_stash.find(hash));
    }
    // Issue #3442: session-local message-plane resolve. Name-table
    // (plane A, orch:spawn-agent put-on-ok) first so the single-agent
    // MVP is unchanged — one pointer miss on the hash, no extra atomic.
    // AgentScope::find (plane B, orch:scope-spawn) is the fallback so
    // supervised agents are reachable by orch:agent-send / recv / ask
    // / agent-join. Same Evaluator only. Scope remains sole reservation
    // owner — no second put, no proxy with reserved_memory_bytes > 0,
    // no process-global AgentRegistry. Same-name in both planes:
    // name-table wins (do not auto-put scope handles). Soft / Off:
    // pointer walk, zero extra gauge (reuse scope-resolve-miss if a
    // host already polls orch:scope-resolve; no new query key).
    aura::orch::AgentHandle* resolve_aura_agent(Evaluator& ev, const std::string& name) {
        if (ev.agent_names_) {
            if (auto* h = ev.agent_names_->find(name))
                return h;
        }
        if (auto* scope = aura::orch::find_agent_scope(static_cast<void*>(&ev)))
            return scope->find(name);
        return nullptr;
    }
    // Issue #4138: plane-detecting resolve for orch:agent-join — same
    // #3442 walk (name-table first, then session-local scope), plus a
    // resolve-plane out-param so the join prim can run the Scope compact
    // once after Done-path cleanup on a Scope-owned handle (three-plane
    // hygiene; #3776 compact sites did not cover the single-join path).
    // Name-table hits leave *scope_hit null — the table already erases
    // reclaimable-clean slots on find (#3598). Pointer walk only; no new
    // atomic, no new query key, no second registry.
    aura::orch::AgentHandle* resolve_aura_agent(Evaluator& ev, const std::string& name,
                                                aura::orch::AgentScope** scope_hit) {
        if (scope_hit)
            *scope_hit = nullptr;
        if (ev.agent_names_) {
            if (auto* h = ev.agent_names_->find(name))
                return h;
        }
        if (auto* scope = aura::orch::find_agent_scope(static_cast<void*>(&ev))) {
            if (auto* h = scope->find(name)) {
                if (scope_hit)
                    *scope_hit = scope;
                return h;
            }
        }
        return nullptr;
    }
    // Issue #1717: RAII swap of evaluator workspace onto a temporary
    // WorkspaceTree child. Restores flat/pool and delete_child on scope exit
    // (exception-safe; closes the bare-swap UAF / leak window).
    class WorkspaceSwapGuard {
    public:
        WorkspaceSwapGuard(Evaluator& ev, WorkspaceTree& tree, const char* child_name)
            : ev_(ev)
            , tree_(tree)
            , saved_flat_(ev.workspace_flat())
            , saved_pool_(ev.workspace_pool())
            , ws_id_(tree.create_child(child_name, tree.active_idx(), saved_flat_, saved_pool_))
            , valid_(ws_id_ > 0) {
            if (!valid_)
                return;
            tree_.ensure_local_flat(ws_id_);
            auto& ws = tree_.nodes_[ws_id_];
            // Public setters (guard lives outside Evaluator friend body).
            ev_.set_workspace_flat(ws.flat);
            ev_.set_workspace_pool(ws.pool);
        }
        ~WorkspaceSwapGuard() { release(); }
        WorkspaceSwapGuard(const WorkspaceSwapGuard&) = delete;
        WorkspaceSwapGuard& operator=(const WorkspaceSwapGuard&) = delete;
        WorkspaceSwapGuard(WorkspaceSwapGuard&&) = delete;
        WorkspaceSwapGuard& operator=(WorkspaceSwapGuard&&) = delete;
        [[nodiscard]] bool valid() const noexcept { return valid_; }
        void release() noexcept {
            if (!valid_)
                return;
            ev_.set_workspace_flat(saved_flat_);
            ev_.set_workspace_pool(saved_pool_);
            tree_.delete_child(ws_id_);
            (void)ev_.trim_workspace_tree_dead_tail();
            valid_ = false;
        }

    private:
        Evaluator& ev_;
        WorkspaceTree& tree_;
        ast::FlatAST* saved_flat_;
        ast::StringPool* saved_pool_;
        std::uint32_t ws_id_;
        bool valid_;
    };
    // Issue #3728: Aura spawn apply. Serialized default (region_key==0 /
    // Soft/Off / region concurrency off / SingleWriter) still takes
    // per-Evaluator agent_apply_mu_. Production + region concurrency +
    // ScopedParallel + non-zero key skips that mutex only when this
    // Evaluator has no live body on the same key (#4062). Issue #4423:
    // SingleWriter must not skip from a non-zero key alone. Does not
    // call decide_isolation (spawn is not a batch). Production non-pure
    // parallel-intend uses this gate too (#4383). Quota try_acquire
    // reject never reaches here (#2158 AC5).
    // Placed after WorkspaceSwapGuard so #3442 AC3 (resolve_aura_agent
    // window has no extra atomic) stays a pointer walk.
    // Issue #4783: per-scope body outcome tally for orch:scope-spawn /
    // orch:scope-join-all. The body used to swallow every error, so a
    // throwing body joined as ok:#t status:ok. Bodies now record their
    // failure (name + message) here and join-all drains it into
    // err-count / errors / status partial (same face as supervise-batch).
    // reclaim_epoch: bumped by a non-Ok join; a body spawned before the
    // bump that had not started yet is cancelled deterministically (counted
    // in cancelled-count at the next join) instead of running "0-2 of 4"
    // times at some later point.
    struct ScopeBodyTally {
        std::mutex mu;
        // Issue #4861: `errors` is the ATTEMPT log (every failed attempt).
        // `failed` holds the bodies whose LAST attempt failed - a body that
        // failed, was restarted (RestartN) and then succeeded is NOT a
        // failure any more (it must not drive err-count / status partial).
        // `failed_pos` keeps `failed` ordered (the report's errors list is
        // consumed in spawn-completion order by the #4783 contract).
        std::vector<std::pair<std::string, std::string>> errors;
        std::vector<std::pair<std::string, std::string>> failed;
        std::unordered_map<std::string, std::size_t> failed_pos;
        std::uint64_t attempt_errors = 0;
        std::uint64_t ok = 0;
        std::uint64_t cancelled = 0;
        std::atomic<std::uint64_t> reclaim_epoch{0};
    };
    std::mutex g_scope_body_tally_mu;
    std::unordered_map<const void*, std::shared_ptr<ScopeBodyTally>> g_scope_body_tallies;
    std::shared_ptr<ScopeBodyTally> scope_body_tally(const void* scope) {
        std::scoped_lock<std::mutex> lk(g_scope_body_tally_mu);
        auto& slot = g_scope_body_tallies[scope];
        if (!slot)
            slot = std::make_shared<ScopeBodyTally>();
        return slot;
    }
    // Keep a process-local scheduler for orch:spawn-agent tests (stdin-friendly).
    // Lazy-init: shared across calls in-process; stopped on process exit.
    //
    // Issue #4831: "process exit" is not the static destructor below — it is
    // main.cpp's atexit(aura_reset_runtime), which runs BEFORE static
    // destructors (atexit handlers are LIFO). That teardown frees the
    // process-global hash/pair/string heaps. An agent body still polling
    // orch:agent-recv on a worker thread keeps minting into them, so the
    // free raced the mint (SIGSEGV at exit, si_addr outside any loaded
    // module; ~5-13% of the #4831 repro). ensure() therefore registers its
    // own atexit handler AFTER main's: LIFO makes it run first, quiescing
    // the workers before the runtime teardown.
    void orch_sched_stop_at_exit();
    struct OrchSchedHolder : ::aura::core::NoCopy {
        std::unique_ptr<aura::serve::Scheduler> sched;
        std::thread runner;
        std::mutex mu;
        void ensure(int workers = 2) {
            std::scoped_lock lock(mu);
            if (sched)
                return;
            sched = std::make_unique<aura::serve::Scheduler>(workers);
            // Issue #4726: this holder OWNS the scheduler for the process
            // lifetime (ensure() never replaces it) and stops it in the
            // destructor, so it must not let the IO loop self-destruct: an
            // idle auto-stop stopped the workers while the orch primitives
            // kept spawning onto them, so every later scope-spawn body never
            // ran and scope-join-all reported timeout (all waiters unwoken).
            sched->set_idle_auto_stop(false);
            // Issue #4756: decide the #3586 / #3476 / #3950 start gates on
            // THIS thread, before the runner exists. The caller owns the
            // production face window it started the holder under (obs
            // facade: apply_production_audit_defaults → spawn → dev
            // restore); leaving the decision to the new thread raced that
            // restore and aborted a start that was armed when requested.
            sched->evaluate_start_gate();
            runner = std::thread([this] { sched->run(); });
            // Issue #5054: the CLI orch scheduler runs a real 2-worker
            // scheduler, so its counters (fibers_spawned / fibers_completed /
            // io_events / steal_* / per-worker) must be observable here too.
            // The hooks were only wired by the --serve-async path
            // (src/serve/serve_async.cpp), so (stats:get "orch:metrics")
            // returned void in every CLI program — exactly where agents and
            // fibers are debugged. The scheduler outlives every call (the
            // holder owns it for the process lifetime), so capturing the
            // pointer is safe.
            {
                auto* s = sched.get();
                aura::messaging::g_get_scheduler_metrics = [s]() -> std::string {
                    return s->metrics().to_json();
                };
                aura::messaging::g_reset_scheduler_metrics = [s]() {
                    s->metrics().reset_workers();
                };
            }
            // Issue #4831: registered after main's aura_reset_runtime handler,
            // so it runs before it (atexit is LIFO) and joins the worker
            // threads while the heaps are still intact.
            std::atexit(&orch_sched_stop_at_exit);
        }
        // Issue #4831: idempotent; called by the atexit hook above and again
        // by the static destructor (which runs after the atexit handlers).
        void stop_and_join() {
            if (sched)
                sched->stop();
            if (!runner.joinable())
                return;
            // exit() may run the atexit handler on the runner thread itself
            // (a script calling (exit) from inside its own IO loop); joining
            // self is UB. Detach instead — process teardown follows anyway.
            if (runner.get_id() == std::this_thread::get_id())
                runner.detach();
            else
                runner.join();
        }
        ~OrchSchedHolder() { stop_and_join(); }
    };
    // Issue #4847: construct the holder on the FIRST orch call, never at
    // static-init time. ~OrchSchedHolder stops the scheduler and destroys
    // every Fiber it still owns; ~Fiber then unregisters from process-wide
    // registries (fiber registry, tree-walker root segments, linear roots)
    // that are themselves statics. A namespace-scope holder is constructed
    // before those statics (before main) and is therefore destroyed after
    // them: the late ~Fiber locked/erased torn-down storage (SIGSEGV in
    // aura::serve::Fiber::~Fiber at exit, after aura_reset_runtime had
    // already freed the runtime). A function-local static is registered
    // with __cxa_atexit on first use (during main), so it is destroyed
    // before every pre-main static and before the exit handlers registered
    // earlier (aura_reset_runtime at the top of main) — the teardown order
    // a029752df shipped with and the one #3437 must not regress again.
    OrchSchedHolder& orch_sched_holder() {
        static OrchSchedHolder holder;
        return holder;
    }
    // Issue #4831: atexit handlers are LIFO. This hook is registered after
    // main's aura_reset_runtime handler, so it runs before it and quiesces
    // the orch workers while the process-global heaps are still intact.
    // stop_and_join is idempotent with ~OrchSchedHolder.
    void orch_sched_stop_at_exit() {
        orch_sched_holder().stop_and_join();
    }
    // Issue #4843: in --serve / --serve-async-bench a scheduler is already
    // running for this process. Spawning orch agents onto a SECOND
    // scheduler left Fiber::join registering the joiner on g_scheduler (the
    // running one) while the target lived on the holder's scheduler, so
    // agent-join never waited and reported "reclaimed" at 0 ms. Prefer the
    // process scheduler whenever one exists; the holder stays for plain
    // --load (no scheduler at all).
    aura::serve::Scheduler& orch_scheduler() {
        // Issue #4424 shape: the caller fiber's own scheduler is the one
        // that can wake a joiner parked in this same fiber.
        if (auto* cur = aura::serve::g_current_fiber) {
            if (auto* owner = cur->owner_sched())
                return *owner;
        }
        // Not called from a fiber: use the holder. Do NOT fall through to
        // the process-global g_scheduler here: outside a fiber it may name a
        // scheduler this Evaluator does not own, and destroying the agent
        // fiber from the wrong owner crashes in Fiber::~Fiber at exit.
        // Issue #4847: the holder is a function-local static — its teardown
        // order (see orch_sched_holder) is what keeps the late ~Fiber ahead
        // of the process registries and the exit-time runtime reset.
        auto& holder = orch_sched_holder();
        holder.ensure(2);
        return *holder.sched;
    }
    // Issue #4783: message of an error value (tenant-fenced like display).
    std::string spawn_body_error_message(Evaluator& ev, const EvalValue& v) {
        std::string msg = "runtime error";
        if (!types::is_error(v))
            return msg;
        const auto idx = types::as_error_idx(v);
        if (idx >= ev.error_values_.size())
            return msg;
        const auto& payload = ev.error_values_[idx];
        if (types::is_string(payload)) {
            const auto sidx = types::as_string_idx(payload);
            if (ev.inrange_string_tenant_allows(sidx, /*required_effects=*/0,
                                                "orch:scope-join-all"))
                msg = ev.copy_string_heap_at(sidx);
            return msg;
        }
        // Issue #4850: a raised symbol / hash is a structured failure payload,
        // not an opaque "runtime error". Render it the way display would so
        // the orch layer can branch on it (e.g. 'rate-limited, hash "code").
        if (types::is_void(payload) || types::is_unspecified(payload))
            return msg;
        msg =
            aura::compiler::format_value(payload, ev.string_heap(), ev.pairs(), 0, &ev.primitives(),
                                         ev.keyword_table(), ev.vector_heap(), ev.symbol_table());
        return msg;
    }
    // Issue #4783: returns the body failure (nullopt = applied cleanly).
    // Issue #4842: a scope/agent body spawned from INSIDE another agent
    // body must not queue on agent_apply_mu_ — the outer body holds it for
    // its whole lifetime, so the child could only start after the parent
    // returned (join-all therefore always timed out and ran the children
    // afterwards). Nested bodies run under the parent's orchestration, the
    // same way #4717 lets thread-backend fiber bodies share one Evaluator.
    //
    // Issue #4842 (fiber:spawn boundary): the waiver must also cross a
    // fiber:spawn body, not only a scheduler-fiber child. Its parent body
    // holds the gate, so a child that queued on it could only start after
    // the parent's join returned. Three sources of "already inside a
    // body": this thread's gate depth (same thread as the holder), the
    // per-fiber soft-window flag (#4853, survives a worker migration), and
    // the per-execution-context inherited flag set by fiber:spawn (thread
    // backend + serve backend, #4842).
    bool nested_body_context() {
        if (Evaluator::agent_apply_hold_depth() > 0)
            return true;
        if (aura::serve::g_current_fiber != nullptr &&
            aura::serve::g_current_fiber->orch_agent_boundary_active())
            return true;
        return aura::core::fiber_ctx::active().orch_body_inherited;
    }
    // Issue #4842: the caller's effective hold for the other apply paths
    // (parallel-intend / supervise-batch) — same three sources, so a body
    // that migrated or was reached through fiber:spawn still re-enters its
    // own orchestration window instead of queueing on the gate it holds.
    int effective_agent_apply_hold() {
        const int depth = Evaluator::agent_apply_hold_depth();
        return nested_body_context() ? std::max(depth, 1) : 0;
    }
    std::optional<std::string> apply_spawn_closure_maybe_locked(Evaluator& ev, std::uint64_t cid,
                                                                std::uint64_t region_key,
                                                                bool parent_holds_gate = false) {
        if (cid == 0)
            return std::nullopt;
        std::optional<std::string> failure;
        if (region_key == 0)
            region_key = Evaluator::parallel_task_region_key();
        const auto prev_tls = Evaluator::parallel_task_region_key();
        const bool stamped = region_key != 0 && region_key != prev_tls;
        if (stamped)
            Evaluator::note_parallel_task_region_key(region_key);
        // Issue #4062: Soft/Off passes region_fast=false and does not
        // touch the inflight set. Same key collides into agent_apply_mu_.
        // Issue #4423: SingleWriter also passes region_fast=false.
        // RegionExclusive skip stays only while ScopedParallel is on.
        const bool region_fast = aura::compiler::typed_audit::production_defaults_active() &&
                                 ev.workspace_region_concurrency_enabled() &&
                                 ev.scoped_parallel_enabled() && region_key != 0;
        auto run = [&ev, cid, &failure]() {
            if (!agent_cid_live(ev, cid)) {
                agent_note_closure_freed_call(ev);
                failure = "closure-freed";
                return;
            }
            auto opt = ev.apply_closure(cid, {});
            if (!opt)
                failure = "apply-failed";
            else if (types::is_error(*opt))
                failure = spawn_body_error_message(ev, *opt);
        };
        if (parent_holds_gate) {
            // Nested body: the parent already serialized this Evaluator's
            // agent apply window. Mark the depth so this body's own nested
            // spawns inherit the waiver, and run without taking the mutex.
            Evaluator::push_agent_apply_hold();
            struct NestedHoldPop : ::aura::core::NoCopy {
                ~NestedHoldPop() { Evaluator::pop_agent_apply_hold(); }
            } nested_pop;
            run();
        } else {
            ev.gate_spawn_apply_region(
                region_key, region_fast, run,
                [](std::uint64_t wait_us) {
                    aura::orch::g_orch_module_stats.agent_apply_lock_acquisitions_total.fetch_add(
                        1, std::memory_order_relaxed);
                    aura::orch::g_orch_module_stats.agent_apply_lock_wait_us_total.fetch_add(
                        wait_us, std::memory_order_relaxed);
                },
                agent_apply_gate_retry, aura::orch::orch_current_fiber_id());
        }
        if (stamped) {
            if (prev_tls != 0)
                Evaluator::note_parallel_task_region_key(prev_tls);
            else
                Evaluator::clear_parallel_task_region_key();
        }
        return failure;
    }
    // Issue #4394: orch:supervise-batch apply. Same gate as spawn-agent
    // (#4062) and production parallel-intend (#4383). region_fast is the
    // batch skip_mu predicate (RegionConcurrent + production + workspace
    // region concurrency + ScopedParallel) and a non-zero key — not a
    // second isolation model. Same key joins spawn_region_inflight_ and
    // does not overlap. Distinct keys skip ev.agent_apply_mu_ only when
    // that predicate is true (#4423: SingleWriter stays on the mutex).
    // Missing keys and Soft / Off take that shared mutex (region_fast
    // false). :watch-scope #f must not allocate a private mutex. A
    // caller already inside the gate does not lock ev.agent_apply_mu_
    // again (#4383).
    template <class Body>
    void run_supervised_apply(Evaluator& ev, bool skip_mu, bool use_eval_gate,
                              int caller_apply_hold, std::uint64_t rkey, Body&& body) {
        if (use_eval_gate) {
            ev.gate_spawn_apply_region(
                rkey, /*region_fast=*/skip_mu && rkey != 0, std::forward<Body>(body),
                [](std::uint64_t wait_us) {
                    aura::orch::g_orch_module_stats.agent_apply_lock_acquisitions_total.fetch_add(
                        1, std::memory_order_relaxed);
                    aura::orch::g_orch_module_stats.agent_apply_lock_wait_us_total.fetch_add(
                        wait_us, std::memory_order_relaxed);
                },
                agent_apply_gate_retry, aura::orch::orch_current_fiber_id());
            return;
        }
        if (caller_apply_hold == 0) {
            // Issue #4853: same fiber-aware wait as the gate path -- do not
            // pin the worker thread on the apply mutex.
            std::unique_lock<std::mutex> lock(ev.agent_apply_mu_, std::defer_lock);
            while (!lock.try_lock())
                agent_apply_gate_retry();
            std::forward<Body>(body)();
            return;
        }
        std::forward<Body>(body)();
    }
    // Issue #1236: JSON string escape for LLM payload construction.
    std::string json_escape(std::string_view s) {
        return aura::json::escape(s);
    }
    // Issue #1249: bounds-checked string-heap load — never OOB-subscript.
    // Takes the heap by ref so call sites (friend lambdas) pass ev.string_heap_.
    template <typename Heap>
    [[nodiscard]] std::string heap_str_from(const Heap& heap, const EvalValue& v) {
        if (!types::is_string(v))
            return {};
        const auto idx = types::as_string_idx(v);
        if (idx >= heap.size())
            return {};
        return heap[idx];
    }
} // namespace
void register_auto_evolve_primitives(PrimRegistrar add_raw, Evaluator& ev) {
    // Issue #1232 Phase 1: gate all auto-evolve primitives with kCapSelfEvo.
    // Local lambda (not free function) so private Evaluator heaps are reachable
    // the same way other agent register_* lambdas already do.
    // Also wraps agent:/strategy: adds co-registered in this function (same
    // self-evo capability surface historically).
    auto add = [&ev, add_raw = std::move(add_raw)](std::string name, PrimFn fn) {
        add_raw(std::move(name),
                PrimFn{[&ev, fn = std::move(fn)](std::span<const EvalValue> a) -> EvalValue {
                    if (ev.sandbox_mode() &&
                        !ev.has_capability(aura::compiler::security::kCapSelfEvo) &&
                        !ev.has_capability(aura::compiler::security::kCapWildcard)) {
                        ev.bump_capability_denial();
                        return ev.make_refusal_error("capability denied: self-evo required");
                    }
                    return fn(a);
                }});
    };
    // Issue #5033: registration order is the original single-function order.
    RegSplitParts::register_agent_loop_primitives(ev, add);
    RegSplitParts::register_strategy_controller_primitives(ev, add);
    RegSplitParts::register_strategy_evolution_stats_primitives(ev, add);
}
// Issue #5033: agent loop surface (agent:running? / agent:tick).
template <typename AddFn>
void RegSplitParts::register_agent_loop_primitives(Evaluator& ev, AddFn& add) {
    // Issue #2627: auto-evolve-* convenience prims removed; agent:tick keeps loop state.
    // ── Issues #1327 Phase 1: agent service bridge (single entry points) ──
    // Full SelfEvolutionService C++ move is multi-week; Phase 1 exposes
    // agent:tick / agent:running? as the stable Aura surface that forwards
    // to the existing auto-evolve machinery (legacy names still work).
    // Always registered: when AURA_ENABLE_AUTO_EVOLVE=0, agent:tick degrades
    // (lookup of auto-evolve-tick/once fails → false / 0).
    add("agent:running?", [&ev](const auto&) -> EvalValue {
        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
            m->agent_legacy_auto_evolve_hits.fetch_add(1, std::memory_order_relaxed);
        return make_bool(ev.auto_evolve_running_);
    });
    // Issue #2627: one-shot / loop body inlined (was auto-evolve-tick / once).
    add("agent:tick", [&ev](const auto& a) -> EvalValue {
        // Issue #1712: no DBG tick fprintf in the tick body.
        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
            m->agent_tick_total.fetch_add(1, std::memory_order_relaxed);
        auto run_once = [&](std::int64_t detect_cid, std::int64_t fix_cid) -> EvalValue {
            if (!agent_cid_live(ev, detect_cid) || !agent_cid_live(ev, fix_cid)) {
                agent_note_closure_freed_tick(ev);
                return make_int(0);
            }
            auto detect_result = ev.apply_closure(detect_cid, {});
            if (!detect_result)
                return make_int(0);
            EvalValue current = *detect_result;
            std::int64_t fixed = 0;
            while (is_pair(current)) {
                auto idx = as_pair_idx(current);
                if (idx >= ev.pairs_.size())
                    break;
                auto gap = ev.pairs_.load_car(PairSlotId::from_size(idx));
                if (!agent_cid_live(ev, fix_cid)) {
                    agent_note_closure_freed_tick(ev);
                    break;
                }
                auto fix_result = ev.apply_closure(fix_cid, {gap});
                if (fix_result && is_bool(*fix_result) && as_bool(*fix_result))
                    ++fixed;
                current = ev.pairs_.load_cdr(PairSlotId::from_size(idx));
            }
            return make_int(fixed);
        };
        // Background loop state (legacy auto_evolve_* fields).
        if (ev.auto_evolve_running_) {
            if (ev.auto_evolve_detect_closure_ == 0 || ev.auto_evolve_fix_closure_ == 0)
                return make_bool(false);
            if (!agent_cid_live(ev, ev.auto_evolve_detect_closure_) ||
                !agent_cid_live(ev, ev.auto_evolve_fix_closure_)) {
                ev.auto_evolve_running_ = false;
                ev.auto_evolve_detect_closure_ = 0;
                ev.auto_evolve_fix_closure_ = 0;
                agent_note_closure_freed_tick(ev);
                return make_bool(false);
            }
            if (auto* fn = aura::gc_hooks::g_arena_safepoint_check.load(std::memory_order_relaxed))
                fn();
            ++ev.auto_evolve_cycle_count_;
            auto detect_result = ev.apply_closure(ev.auto_evolve_detect_closure_, {});
            if (!detect_result)
                return make_bool(true);
            EvalValue current = *detect_result;
            while (is_pair(current)) {
                auto idx = as_pair_idx(current);
                if (idx >= ev.pairs_.size())
                    break;
                auto gap = ev.pairs_.load_car(PairSlotId::from_size(idx));
                if (!agent_cid_live(ev, ev.auto_evolve_fix_closure_)) {
                    ev.auto_evolve_running_ = false;
                    ev.auto_evolve_detect_closure_ = 0;
                    ev.auto_evolve_fix_closure_ = 0;
                    agent_note_closure_freed_tick(ev);
                    return make_bool(false);
                }
                auto fix_result = ev.apply_closure(ev.auto_evolve_fix_closure_, {gap});
                if (fix_result && is_bool(*fix_result) && as_bool(*fix_result))
                    ++ev.auto_evolve_total_fixed_;
                current = ev.pairs_.load_cdr(PairSlotId::from_size(idx));
            }
            return make_bool(true);
        }
        if (a.size() >= 2 && is_closure(a[0]) && is_closure(a[1]))
            return run_once(as_closure_id(a[0]), as_closure_id(a[1]));
        return make_int(0);
    });
}
// Issue #5033: strategy evolution controller surface (#444).
template <typename AddFn>
void RegSplitParts::register_strategy_controller_primitives(Evaluator& ev, AddFn& add) {
#if AURA_ENABLE_STRATEGY
    // ── Issue #444: strategy evolution controller ────────
    //
    // 3 built-in strategies. Each mutation success bumps
    // the strategy's "successes" counter; a plateau
    // bumps "escalations" + switches the active strategy.
    //
    //   "coverage-greedy" — pick the node with the most
    //     coverage gaps (highest density). Best when the
    //     verify-dirty count is high.
    //   "bug-fix-priority" — pick the node that's been
    //     failing assertions. Best when verify-dirty has
    //     kAssertionDirty set on many nodes.
    //   "minimal-mutation" — pick the smallest mutation
    //     that might help (single-line change). Best when
    //     prior mutations caused regressions.
    //
    // The controller is rule-based (no PID in the MVP —
    // the PID + pheromone accumulation comes in a follow-
    // up issue once the baseline coverage curves are
    // established). The escalation rule:
    //   if (coverage_delta < threshold) &&
    //      (successes_in_window == 0):
    //     escalate (e.g. coverage-greedy → bug-fix-priority)
    // Issue #1714: invalid name / bad args return tagged make_merr pairs
    // (not silent make_void) so EDSL callers can distinguish typos from
    // success (int) and from deliberate void returns elsewhere.
    // Issue #1973: commercial strategy: vertical (AURA_ENABLE_STRATEGY).
    add("strategy:set-strategy", [&ev](const auto& a) -> EvalValue {
        if (a.empty() || !is_string(a[0]))
            return ev.make_merr("bad-arg", "usage: (strategy:set-strategy strategy-name)");
        auto idx = as_string_idx(a[0]);
        if (idx >= ev.string_heap_.size())
            return ev.make_merr("bad-arg", "string index out of range");
        const std::string& name = ev.string_at(idx);
        if (name != "coverage-greedy" && name != "bug-fix-priority" && name != "minimal-mutation") {
            return ev.make_merr(
                "unknown-strategy",
                std::string("unknown strategy: \"") + name +
                    "\" (expected: coverage-greedy | bug-fix-priority | minimal-mutation)");
        }
        {
            // Issue #1720 / #1722: guard active_strategy_ with strategies_mtx_.
            std::unique_lock<std::shared_mutex> lk(ev.strategies_mtx_);
            ev.active_strategy_ = name;
        }
        // Bump the hits counter for the new strategy.
        if (ev.compiler_metrics_) {
            auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics_);
            if (name == "coverage-greedy")
                m->strategy_greedy_hits.fetch_add(1, std::memory_order_relaxed);
            else if (name == "bug-fix-priority")
                m->strategy_bugfix_hits.fetch_add(1, std::memory_order_relaxed);
            else if (name == "minimal-mutation")
                m->strategy_minimal_hits.fetch_add(1, std::memory_order_relaxed);
        }
        return make_int(static_cast<std::int64_t>(name.size()));
    });
    add("strategy:active", [&ev](const auto&) -> EvalValue {
        std::string active;
        {
            std::shared_lock<std::shared_mutex> lk(ev.strategies_mtx_);
            if (ev.active_strategy_.empty())
                return make_void();
            active = ev.active_strategy_;
        }
        auto sidx = ev.push_string_heap(std::move(active));
        return make_string(sidx);
    });
    // (strategy:report-success strategy-name) — call
    // after a successful mutation driven by the given
    // strategy. Bumps the strategy's success counter.
    add("strategy:report-success", [&ev](const auto& a) -> EvalValue {
        if (a.empty() || !is_string(a[0]))
            return make_void();
        auto idx = as_string_idx(a[0]);
        if (idx >= ev.string_heap_.size())
            return make_void();
        const std::string& name = ev.string_at(idx);
        if (ev.compiler_metrics_) {
            auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics_);
            if (name == "coverage-greedy")
                m->strategy_greedy_successes.fetch_add(1, std::memory_order_relaxed);
            else if (name == "bug-fix-priority")
                m->strategy_bugfix_successes.fetch_add(1, std::memory_order_relaxed);
            else if (name == "minimal-mutation")
                m->strategy_minimal_successes.fetch_add(1, std::memory_order_relaxed);
        }
        return make_bool(true);
    });
    // (strategy:escalate reason) — record a strategy
    // escalation event (the controller decided to switch
    // strategies due to a coverage plateau or a
    // regression). Reason is a string for observability.
    add("strategy:escalate", [&ev](const auto& a) -> EvalValue {
        if (ev.compiler_metrics_) {
            auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics_);
            m->strategy_escalations.fetch_add(1, std::memory_order_relaxed);
        }
        (void)a;
        return make_bool(true);
    });
#endif // AURA_ENABLE_STRATEGY
}
// Issue #5033: query:strategy-evolution-stats pheromone counters (#444).
template <typename AddFn>
void RegSplitParts::register_strategy_evolution_stats_primitives(Evaluator& ev, AddFn& add) {
    // (query:strategy-evolution-stats) — Issue #444:
    // hash variant of the strategy pheromone counters.
    // 7 fields:
    //   - active-strategy         (string, current)
    //   - greedy-hits / greedy-successes
    //   - bugfix-hits / bugfix-successes
    //   - minimal-hits / minimal-successes
    //   - escalations
    // Always registered (#1973 only gates strategy:* prefix).
    ObservabilityPrims::register_stats_impl(
        "query:strategy-evolution-stats", [&ev](const auto&) -> EvalValue {
            auto build_hash =
                [&](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
                auto* ht = FlatHashTable::create(kBits32);
                if (!ht)
                    return make_void();
                auto meta = ht->metadata();
                auto keys = ht->keys();
                auto vals = ht->values();
                auto hcap = ht->capacity;
                for (auto& [k, v] : kv) {
                    std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
                    for (char c : k)
                        h = (h ^ static_cast<std::uint8_t>(c)) * ::aura::compiler::stats::kFnvPrime;
                    const auto fp = ::aura::compiler::hash::fingerprint(h);
                    auto kidx = ev.push_string_heap(k);
                    EvalValue key_ev = make_string(kidx);
                    bool inserted = false;
                    for (std::size_t at = 0; at < hcap; ++at) {
                        auto idx = ((h >> 1) + at) & (hcap - 1);
                        if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                            meta[idx] = fp;
                            keys[idx] = key_ev.val;
                            vals[idx] = v.val;
                            ht->size++;
                            inserted = true;
                            break;
                        }
                    }
                    if (!inserted) {
                        FlatHashTable::destroy(ht);
                        return make_void();
                    }
                }
                std::size_t hidx = 0;
                {
                    // Issue #4860: unlocked size()+push_back raced a concurrent publish
                    // (double free). Index read, push and stamp are one critical section.
                    std::scoped_lock hlock(ev.hash_tables_mutex());
                    std::scoped_lock slock(ev.alloc_storage_lock_);
                    hidx = g_hash_tables.size();
                    g_hash_tables.push_back(ht);
                    if (g_hash_tenants.size() < g_hash_tables.size())
                        g_hash_tenants.resize(g_hash_tables.size(), 0);
                    g_hash_tenants[hidx] = ev.capability_tenant_id();
                }
                return make_hash(hidx);
            };
            std::uint64_t greedy_h = 0, greedy_s = 0;
            std::uint64_t bugfix_h = 0, bugfix_s = 0;
            std::uint64_t minimal_h = 0, minimal_s = 0;
            std::uint64_t escalations = 0;
            if (ev.compiler_metrics_) {
                auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics_);
                greedy_h = m->strategy_greedy_hits.load(std::memory_order_relaxed);
                greedy_s = m->strategy_greedy_successes.load(std::memory_order_relaxed);
                bugfix_h = m->strategy_bugfix_hits.load(std::memory_order_relaxed);
                bugfix_s = m->strategy_bugfix_successes.load(std::memory_order_relaxed);
                minimal_h = m->strategy_minimal_hits.load(std::memory_order_relaxed);
                minimal_s = m->strategy_minimal_successes.load(std::memory_order_relaxed);
                escalations = m->strategy_escalations.load(std::memory_order_relaxed);
            }
            // active-strategy as a string field (Issue #1720 lock).
            std::string active;
            {
                std::shared_lock<std::shared_mutex> lk(ev.strategies_mtx_);
                active = ev.active_strategy_;
            }
            auto active_idx = ev.push_string_heap(active);
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"active-strategy", make_string(active_idx)},
                {"greedy-hits", make_int(static_cast<std::int64_t>(greedy_h))},
                {"greedy-successes", make_int(static_cast<std::int64_t>(greedy_s))},
                {"bugfix-hits", make_int(static_cast<std::int64_t>(bugfix_h))},
                {"bugfix-successes", make_int(static_cast<std::int64_t>(bugfix_s))},
                {"minimal-hits", make_int(static_cast<std::int64_t>(minimal_h))},
                {"minimal-successes", make_int(static_cast<std::int64_t>(minimal_s))},
                {"escalations", make_int(static_cast<std::int64_t>(escalations))},
            };
            return build_hash(kv);
        });
}
// Issue #5033: synthesize:optimize phase state (args, reference probes, best).
struct SynthesizeOptimizeState {
    std::string fn_name;
    std::string fitness_expr;
    int pop_size = 8;
    int generations = 3;
    double mutation_rate = 0.3;
    bool ref_ready = false;
    int ref_arg_count = -1;
    std::vector<std::string> ref_results;
    std::string baseline;
    std::string best_code;
    double best_fitness = 0.0;
    int best_gen = 0;
    std::vector<std::pair<std::string, double>> elite;
};
void register_synthesize_primitives(PrimRegistrar add_raw, Evaluator& ev,
                                    std::function<void()> destroy_defuse_index) {
    // Issue #1232 Phase 1: gate synthesis primitives with kCapSynthesize.
    // Also wraps query:templates (always registered) for consistent cap checks.
    auto add = [&ev, add_raw = std::move(add_raw)](std::string name, PrimFn fn) {
        add_raw(std::move(name),
                PrimFn{[&ev, fn = std::move(fn)](std::span<const EvalValue> a) -> EvalValue {
                    if (ev.sandbox_mode() &&
                        !ev.has_capability(aura::compiler::security::kCapSynthesize) &&
                        !ev.has_capability(aura::compiler::security::kCapWildcard)) {
                        ev.bump_capability_denial();
                        return ev.make_refusal_error("capability denied: synthesize required");
                    }
                    return fn(a);
                }});
    };
    // Issue #5033: registration order is the original single-function order.
#if AURA_ENABLE_SYNTHESIZE
    RegSplitParts::register_synthesize_template_primitives(ev, add);
#endif
    RegSplitParts::register_synthesize_template_query_primitives(ev, add);
#if AURA_ENABLE_SYNTHESIZE
    RegSplitParts::register_synthesize_define_primitives(ev, add);
    RegSplitParts::register_synthesize_optimize_primitives(ev, add, destroy_defuse_index);
#else
    (void)destroy_defuse_index;
#endif
}
// Issue #5033: synthesize template surface (register-template / fill).
template <typename AddFn>
void RegSplitParts::register_synthesize_template_primitives(Evaluator& ev, AddFn& add) {
    // ═══════════════════════════════════════════════════════════════
    // P15: Synthesize Template Strategy (P0)
    // Issue #1974: commercial synthesis vertical (AURA_ENABLE_SYNTHESIZE).
    // ═══════════════════════════════════════════════════════════════
    // (synthesize:register-template name pattern param-names...)
    add("synthesize:register-template", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.size() < 3 || !is_string(a[0]) || !is_string(a[1]))
            return make_bool(false);
        auto name_idx = as_string_idx(a[0]);
        auto pat_idx = as_string_idx(a[1]);
        if (name_idx >= ev.string_heap_.size() || pat_idx >= ev.string_heap_.size())
            return make_bool(false);
        std::string name = ev.string_at(name_idx);
        std::string pattern = ev.string_at(pat_idx);
        std::vector<std::string> params;
        for (std::size_t i = 2; i < a.size(); ++i) {
            if (is_string(a[i])) {
                auto pidx = as_string_idx(a[i]);
                if (pidx < ev.string_heap_.size())
                    params.push_back(ev.string_at(pidx));
            }
        }
        // Replace or append
        bool found = false;
        for (auto& t : g_template_patterns) {
            if (t.first == name) {
                t.second = pattern;
                found = true;
                break;
            }
        }
        if (!found) {
            g_template_patterns.push_back({name, pattern});
            g_template_params.push_back(params);
        } else {
            // Find the params index
            for (std::size_t i = 0; i < g_template_patterns.size(); ++i) {
                if (g_template_patterns[i].first == name) {
                    g_template_params[i] = params;
                    break;
                }
            }
        }
        return make_bool(true);
    });
    // (synthesize:fill template-name arg-values...)
    add("synthesize:fill", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty() || !is_string(a[0]))
            return make_void();
        auto name_idx = as_string_idx(a[0]);
        if (name_idx >= ev.string_heap_.size())
            return make_void();
        std::string name = ev.string_at(name_idx);
        // Find template
        int ti = -1;
        for (std::size_t i = 0; i < g_template_patterns.size(); ++i) {
            if (g_template_patterns[i].first == name) {
                ti = static_cast<int>(i);
                break;
            }
        }
        if (ti < 0)
            return make_bool(false);
        // Build substitution map
        std::unordered_map<std::string, std::string, aura::core::TransparentStringHash,
                           std::equal_to<>>
            subst;
        if (static_cast<std::size_t>(ti) < g_template_params.size()) {
            auto& pnames = g_template_params[ti];
            for (std::size_t i = 0; i < pnames.size() && i + 1 < a.size(); ++i) {
                if (is_string(a[i + 1])) {
                    auto vidx = as_string_idx(a[i + 1]);
                    if (vidx < ev.string_heap_.size())
                        subst[pnames[i]] = ev.string_at(vidx);
                }
            }
        }
        // Apply {param} substitutions
        std::string pattern = g_template_patterns[ti].second;
        std::string filled;
        std::size_t pos = 0;
        while (pos < pattern.size()) {
            auto open = pattern.find('{', pos);
            if (open == std::string::npos) {
                filled.append(pattern, pos, std::string::npos);
                break;
            }
            filled.append(pattern, pos, open - pos);
            auto close = pattern.find('}', open);
            if (close == std::string::npos) {
                filled.append(pattern, open);
                break;
            }
            auto pname = pattern.substr(open + 1, close - open - 1);
            auto it = subst.find(pname);
            if (it != subst.end())
                filled.append(it->second);
            else
                filled += "{" + pname + "}";
            pos = close + 1;
        }
        // Apply filled code to workspace via set-code
        auto code_idx = ev.push_string_heap(filled);
        auto sc_fn = ev.primitives_.lookup("set-code");
        if (!sc_fn)
            return make_void();
        auto result = (*sc_fn)({make_string(code_idx)});
        // Return the source or true
        if (is_bool(result))
            return result;
        return make_bool(true);
    });
}
// Issue #5033: query:templates engine-level accessor (#561).
template <typename AddFn>
void RegSplitParts::register_synthesize_template_query_primitives(Evaluator& ev, AddFn& add) {
    // Issue #561: (synthesize:list-templates) demoted to
    // stdlib (lib/std/synthesize.aura (synthesize:list-templates)
    // wraps the new (query:templates) primitive below).
    // The C++ primitive was a pure read of g_template_patterns
    // — no state mutation, no LLM call — so it's a textbook
    // stdlib candidate per the decision framework.
    // (query:templates) — Issue #561 engine-level accessor.
    // Returns the list of registered synthesize template names.
    // Exposed so std/stats.aura / std/synthesize.aura can
    // enumerate without touching the static g_template_patterns
    // map directly. Always registered (#1974 only gates synthesize:*).
    sink_query_prim("query:templates", [&ev](const auto&) -> EvalValue {
        EvalValue list = make_void();
        for (auto it = g_template_patterns.rbegin(); it != g_template_patterns.rend(); ++it) {
            auto idx = ev.push_string_heap(it->first);
            auto pid = ev.pairs_.size();
            ev.pairs_.push_back({make_string(idx), list});
            list = make_pair(pid);
        }
        return list;
    });
}
// Issue #5033: synthesize:define LLM strategy (AURA_ENABLE_SYNTHESIZE).
template <typename AddFn>
void RegSplitParts::register_synthesize_define_primitives(Evaluator& ev, AddFn& add) {
    // ═══════════════════════════════════════════════════════════════
    // P16: Synthesize LLM Strategy — synthesize:define
    // Issue #1974: commercial synthesis vertical (AURA_ENABLE_SYNTHESIZE).
    // ═══════════════════════════════════════════════════════════════
    // (synthesize:define name sig [key :val ...])
    //   Generates a function using LLM.
    add("synthesize:define", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.size() < 2 || !is_string(a[0]) || !is_string(a[1]))
            return make_void();
        auto name_idx = as_string_idx(a[0]);
        auto sig_idx = as_string_idx(a[1]);
        if (name_idx >= ev.string_heap_.size() || sig_idx >= ev.string_heap_.size())
            return make_void();
        std::string name = ev.string_at(name_idx);
        std::string sig = ev.string_at(sig_idx);
        std::string prompt_text;
        std::string model = "deepseek-chat";
        std::string examples_text;
        int max_attempts = 5;
        // Parse keyword arguments
        for (std::size_t i = 2; i + 1 < a.size(); i += 2) {
            if (!is_string(a[i]))
                continue;
            auto k_idx = as_string_idx(a[i]);
            if (k_idx >= ev.string_heap_.size())
                continue;
            std::string key = ev.string_at(k_idx);
            if (key == ":prompt" && is_string(a[i + 1])) {
                auto pidx = as_string_idx(a[i + 1]);
                if (pidx < ev.string_heap_.size())
                    prompt_text = ev.string_at(pidx);
            } else if (key == ":model" && is_string(a[i + 1])) {
                auto midx = as_string_idx(a[i + 1]);
                if (midx < ev.string_heap_.size())
                    model = ev.string_at(midx);
            } else if (key == ":examples" && is_string(a[i + 1])) {
                auto eidx = as_string_idx(a[i + 1]);
                if (eidx < ev.string_heap_.size())
                    examples_text = ev.string_at(eidx);
            } else if (key == ":max-attempts" && is_int(a[i + 1])) {
                max_attempts = static_cast<int>(as_int(a[i + 1]));
            }
        }
        // Issue #5512: an unbounded :max-attempts loops synchronous POSTs
        // through every endpoint outage; cap the retry budget.
        max_attempts = std::clamp(max_attempts, 1, kBits16);
        // Issue #5512: the http-post primitive is read out of the primitive
        // table and called directly below, so dispatch never infers the
        // Network effect from the http-* name. Gate the outbound call here,
        // before the API key is read or any text leaves the heap.
        if (!ev.require_effect(aura::compiler::security::kEffectNetwork, "synthesize:define")) {
            return ev.make_refusal_error(aura::compiler::security::format_deny_reason(
                aura::compiler::security::kEffectNetwork, ev.capability_tenant_id(),
                "synthesize:define"));
        }
        // Build prompt: construct a simple instruction string
        std::string instruction =
            "Define a function named " + name + " in Aura Lisp with signature: " + sig + ".\n";
        if (!prompt_text.empty())
            instruction += "Task: " + prompt_text + ".\n";
        if (!examples_text.empty())
            instruction += "Examples: " + examples_text + "\n";
        // Get API key
        auto getenv_fn = ev.primitives_.lookup("getenv");
        std::string api_key;
        if (getenv_fn) {
            auto kidx = ev.push_string_heap("LLM_API_KEY");
            auto kr = (*getenv_fn)({make_string(kidx)});
            if (is_string(kr)) {
                auto ai = as_string_idx(kr);
                if (ai < ev.string_heap_.size())
                    api_key = ev.string_at(ai);
            }
        }
        if (api_key.empty())
            return make_string(0);
        // Get http-post primitive
        auto http_fn = ev.primitives_.lookup("http-post");
        if (!http_fn)
            return make_void();
        // Get API URL
        std::string api_url = "https://api.deepseek.com/v1/chat/completions";
        if (getenv_fn) {
            auto uidx = ev.push_string_heap("LLM_API_URL");
            auto ur = (*getenv_fn)({make_string(uidx)});
            if (is_string(ur)) {
                auto ui = as_string_idx(ur);
                if (ui < ev.string_heap_.size() && !ev.string_at(ui).empty())
                    api_url = ev.string_at(ui);
            }
        }
        // Auto-fix loop
        std::string last_error;
        for (int attempt = 0; attempt < max_attempts; ++attempt) {
            // Issue #1236 Phase 1: JSON-escape all interpolated fields
            // (model, instruction, last_error) to prevent payload injection.
            std::string user_content = instruction;
            if (!last_error.empty())
                user_content += " Previous attempt error: " + last_error + ". Fix it.";
            std::string body;
            body += "{\n";
            body += "  \"model\": \"" + json_escape(model) + "\",\n";
            body += "  \"messages\": [\n";
            body += "    {\"role\": \"system\", \"content\": \"You are Aura Lisp. Return ONLY "
                    "valid Aura code. No markdown.\"},\n";
            body +=
                "    {\"role\": \"user\", \"content\": \"" + json_escape(user_content) + "\"}\n";
            body += "  ]\n";
            body += "}\n";
            auto bi = ev.push_string_heap(body);
            auto ui2 = ev.push_string_heap(api_url);
            // Issue #1236: do not leave API key permanently on the string heap —
            // push, call, then scrub the slot.
            auto ki = ev.push_string_heap(api_key);
            auto resp = (*http_fn)({make_string(ui2), make_string(bi), make_string(ki)});
            // Scrub key material from the heap after the call.
            if (ki < ev.string_heap_.size()) {
                auto& slot = ev.mutable_string_at(ki);
                std::fill(slot.begin(), slot.end(), '\0');
                slot.clear();
                ev.string_heap_.note_write(ki); // Issue #4548
            }
            if (!is_string(resp))
                continue;
            auto ri = as_string_idx(resp);
            if (ri >= ev.string_heap_.size())
                continue;
            auto& response = ev.mutable_string_at(ri);
            // Issue #1715: extract choices[0].message.content via json-parse +
            // hash-ref structure walk (replaces prior substring content scan).
            // Handles pretty-print whitespace, embedded quotes, null content;
            // size-capped. Unicode \uXXXX is decoded by json-parse.
            constexpr std::size_t kMaxSynthCodeBytes = 256uz * 1024;
            std::string code;
            auto parse_fn = ev.primitives_.lookup("json-parse");
            auto href_fn = ev.primitives_.lookup("hash-ref");
            if (parse_fn && href_fn) {
                auto root = (*parse_fn)({make_string(ri)});
                auto push_key = [&ev](const char* k) -> EvalValue {
                    auto i = ev.push_string_heap(k);
                    return make_string(i);
                };
                if (is_hash(root)) {
                    auto choices = (*href_fn)({root, push_key("choices")});
                    if (is_pair(choices)) {
                        auto cidx = as_pair_idx(choices);
                        if (cidx < ev.pairs_.size()) {
                            auto choice0 = ev.pairs_.load_car(PairSlotId::from_size(cidx));
                            if (is_hash(choice0)) {
                                auto message = (*href_fn)({choice0, push_key("message")});
                                if (is_hash(message)) {
                                    auto content = (*href_fn)({message, push_key("content")});
                                    if (is_string(content)) {
                                        auto sidx = as_string_idx(content);
                                        if (sidx < ev.string_heap_.size()) {
                                            code = ev.string_at(sidx);
                                            if (code.size() > kMaxSynthCodeBytes)
                                                code.resize(kMaxSynthCodeBytes);
                                        }
                                    }
                                    // null / non-string content → empty (retry)
                                }
                            }
                        }
                    }
                }
            }
            if (code.empty())
                continue;
            // Try set-code
            auto ci = ev.push_string_heap(code);
            auto sc_fn = ev.primitives_.lookup("set-code");
            if (!sc_fn)
                continue;
            auto sc_r = (*sc_fn)({make_string(ci)});
            if (!is_bool(sc_r) || !as_bool(sc_r)) {
                last_error = "syntax error";
                continue;
            }
            // Try typecheck (Issue #107 part 4: inline, no lock).
            // Going through the typecheck-current primitive would
            // re-enter workspace_mtx_ and deadlock.
            {
                std::string msg = ev.run_typecheck_no_lock();
                if (msg.find("error") != std::string::npos ||
                    msg.find("unbound") != std::string::npos) {
                    last_error = msg;
                    continue;
                }
            }
            // Success. Issue #107 part 4: this site deliberately avoids
            // taking workspace_mtx_ (the typecheck-current primitive would
            // re-enter the lock and deadlock). The manual bump is therefore
            // outside the #1904 migration scope — see Issue #107 part 4.
            const auto agent_ver = ev.defuse_version_.fetch_add(1, std::memory_order_acq_rel) +
                                   1; // #1904-allow legacy-lock
            ev.advance_defuse_stale_floor(agent_ver);
            ev.total_mutations_.fetch_add(1, std::memory_order_relaxed);
            auto src_fn = ev.primitives_.lookup("current-source");
            if (src_fn) {
                auto src = (*src_fn)({});
                return src;
            }
            return make_bool(true);
        }
        return make_bool(false);
    });
}
// Issue #5033: synthesize:optimize genetic strategy (AURA_ENABLE_SYNTHESIZE).
template <typename AddFn>
void RegSplitParts::register_synthesize_optimize_primitives(
    Evaluator& ev, AddFn& add, std::function<void()> destroy_defuse_index) {
    // ═══════════════════════════════════════════════════════════════
    // P17: Synthesize Genetic Strategy — synthesize:optimize
    // ═══════════════════════════════════════════════════════════════
    // (synthesize:optimize name [key :val ...])
    //   Uses genetic algorithm to optimize a function.
    //   Keywords: :population, :generations, :mutation-rate,
    //             :fitness or :benchmark (benchmark expression)
    //   Issue #4267 contract:
    //   - Default score = baseline-agreement rate: probe calls run on the
    //     baseline first to record reference results, then candidates score
    //     by matching them (semantic-preserving). This is NOT task
    //     correctness — the application owns the task gate via :fitness.
    //   - Code length is a tiebreaker added only after the agreement term;
    //     at < 1.0 it can never flip an agreement ordering (steps ≥ 250).
    //   - With :fitness / :benchmark, that expression is what gets eval'd
    //     after the candidate is bound; its numeric value is the score.
    //     A non-numeric result rejects the candidate (task gate failed).
    //   Creates variants, evaluates fitness, returns best.
    add("synthesize:optimize",
        [&ev, destroy_defuse_index](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty() || !is_string(a[0]))
                return make_void();
            auto name_idx = as_string_idx(a[0]);
            if (name_idx >= ev.string_heap_.size())
                return make_void();
            std::string fn_name = ev.string_at(name_idx);
            int pop_size = 8;
            int generations = 3;
            double mutation_rate = 0.3;
            std::string fitness_expr; // optional user-provided fitness expr
            // Issue #4267: option keys arrive keyword-tagged from the script
            // surface (Issue #63 Phase 3) — resolve both string and keyword
            // keys. The string-only parse silently dropped every :keyword
            // option, so :fitness / :benchmark never reached the eval path.
            for (std::size_t i = 1; i + 1 < a.size(); i += 2) {
                std::string key;
                if (is_string(a[i])) {
                    auto k_idx = as_string_idx(a[i]);
                    if (k_idx < ev.string_heap_.size())
                        key = ev.string_at(k_idx);
                } else if (types::is_keyword(a[i])) {
                    auto k_idx = types::as_keyword_idx(a[i]);
                    if (k_idx < ev.keyword_table_.size())
                        key = ev.keyword_table_[k_idx];
                } else {
                    continue;
                }
                if (key.empty())
                    continue;
                if (key == ":population" && is_int(a[i + 1]))
                    pop_size = static_cast<int>(as_int(a[i + 1]));
                else if (key == ":generations" && is_int(a[i + 1]))
                    generations = static_cast<int>(as_int(a[i + 1]));
                else if (key == ":mutation-rate" && is_float(a[i + 1]))
                    mutation_rate = as_float(a[i + 1]);
                else if ((key == ":fitness" || key == ":benchmark") && is_string(a[i + 1])) {
                    auto fi = as_string_idx(a[i + 1]);
                    if (fi < ev.string_heap_.size())
                        fitness_expr = ev.string_at(fi);
                }
            }
            if (pop_size < 2)
                pop_size = 2;
            if (pop_size > kFifty)
                pop_size = kFifty;
            if (generations < 1)
                generations = 1;
            // Get baseline source — use :workspace to read the user's set-code'd
            // script (the function to optimize), NOT the per-eval source (which
            // would be the surrounding synthesize:optimize call itself, causing
            // mutations to recursive-call this primitive → stack overflow).
            // Same root cause as colony-no-fns (commit 6d88544).
            auto src_fn = ev.primitives_.lookup("current-source");
            if (!src_fn)
                return make_void();
            // Intern :workspace keyword (lookup or add to ev.keyword_table_).
            std::uint64_t ws_kw = 0;
            bool ws_found = false;
            for (; ws_kw < ev.keyword_table_.size(); ++ws_kw) {
                if (ev.keyword_table_[ws_kw] == ":workspace") {
                    ws_found = true;
                    break;
                }
            }
            if (!ws_found) {
                ws_kw = ev.intern_keyword_slot(":workspace");
            }
            auto cs_result = (*src_fn)({types::make_keyword(ws_kw)});
            if (!is_string(cs_result))
                return make_void();
            auto cs_idx = as_string_idx(cs_result);
            if (cs_idx >= ev.string_heap_.size())
                return make_void();
            std::string baseline = ev.string_at(cs_idx);
            // Issue #4267: baseline reference behavior — the first
            // compute_fitness call (the baseline) records probe results;
            // variants must match them (semantic-preserving optimize).
            SynthesizeOptimizeState st;
            st.fn_name = fn_name;
            st.fitness_expr = fitness_expr;
            st.pop_size = pop_size;
            st.generations = generations;
            st.mutation_rate = mutation_rate;
            st.baseline = baseline;
            std::string& best_code = st.best_code;
            double& best_fitness = st.best_fitness;
            int& best_gen = st.best_gen;
            best_code = baseline;
            best_fitness = RegSplitParts::synth_optimize_compute_fitness(ev, st, baseline);
            best_gen = 0;
            RegSplitParts::synth_optimize_evolve(ev, st);
            // Apply best to workspace
            auto bi = ev.push_string_heap(best_code);
            auto sc_fn = ev.primitives_.lookup("set-code");
            if (sc_fn)
                (*sc_fn)({make_string(bi)});
            // Issue #1904: removed redundant bump — synthesize:optimize
            // path doesn't currently use MutationBoundaryGuard; the
            // mutation scope needs its own Guard wrap. Marked TODO.
            // (ASAN fix #107 leak) delete the old index.
            destroy_defuse_index();
            auto gs = std::to_string(best_gen);
            auto gi = ev.push_string_heap(gs);
            auto fs = std::to_string(best_fitness);
            auto fi = ev.push_string_heap(fs);
            auto p1 = ev.pairs_.size();
            ev.pairs_.push_back({make_string(gi), make_string(fi)});
            return make_pair(p1);
        });
}
// Issue #5033: synthesize:optimize probe-result classifier (#4267).
std::string RegSplitParts::synth_optimize_classify_probe(Evaluator& ev, const EvalValue& v) {
    if (is_error(v))
        return "E";
    if (is_void(v))
        return "V";
    if (is_bool(v))
        return as_bool(v) ? "T" : "F";
    if (is_int(v))
        return "i" + std::to_string(as_int(v));
    if (is_float(v))
        return "f" + std::to_string(as_float(v));
    if (is_string(v)) {
        auto si = as_string_idx(v);
        if (si < ev.string_heap_.size())
            return "s" + ev.string_at(si);
        return "S";
    }
    if (is_pair(v)) {
        auto pi = as_pair_idx(v);
        if (pi >= ev.pairs_.size())
            return "P";
        const auto cell = ev.pairs_.load_slot(PairSlotId::from_size(pi));
        std::string car_tok;
        if (is_error(cell.car))
            car_tok = "E";
        else if (is_int(cell.car))
            car_tok = "i" + std::to_string(as_int(cell.car));
        else if (is_float(cell.car))
            car_tok = "f" + std::to_string(as_float(cell.car));
        else
            car_tok = "O";
        return "p(" + car_tok + " ...)";
    }
    return "O";
}
// Issue #5033: synthesize:optimize baseline-agreement fitness phase (#4267).
double RegSplitParts::synth_optimize_compute_fitness(Evaluator& ev, SynthesizeOptimizeState& st,
                                                     const std::string& src) {
    auto& fitness_expr = st.fitness_expr;
    auto& fn_name = st.fn_name;
    auto& ref_ready = st.ref_ready;
    auto& ref_arg_count = st.ref_arg_count;
    auto& ref_results = st.ref_results;
    auto classify_probe = [&ev](const EvalValue& v) -> std::string {
        return RegSplitParts::synth_optimize_classify_probe(ev, v);
    };
    // Fitness: generate synthetic test inputs and eval the function
    // to measure agreement with the baseline + cost.
    //
    // Strategy:
    // 1. Parse variant source, count function args by scanning for fn_name
    // 2. Generate probe inputs (ints, pairs, etc.) based on arg count
    // 3. Eval each probe: (fn_name arg...); the baseline pass records
    //    result classifications, variants score by matching them
    // 4. Code length is a tiebreaker only — agreement dominates
    //
    // If :fitness keyword is provided, use that expression instead.
    if (!fitness_expr.empty()) {
        // Issue #4267: the user's :fitness / :benchmark expression
        // is what gets eval'd. Bind the candidate's definitions
        // into top_ first (the caller has set-code'd + typechecked
        // it), then eval the EXPRESSION — the old code eval'd the
        // candidate source (a define form), which is non-numeric,
        // so every candidate scored 0 and the expression never
        // influenced the ranking.
        auto ec_fn = ev.primitives_.lookup("eval-current");
        if (ec_fn)
            (*ec_fn)({});
        auto fi = ev.push_string_heap(fitness_expr);
        auto eval_fn = ev.primitives_.lookup("eval");
        if (eval_fn) {
            auto r = (*eval_fn)({make_string(fi)});
            if (is_float(r))
                return as_float(r);
            if (is_int(r))
                return static_cast<double>(as_int(r));
        }
        // Non-numeric fitness = the candidate failed the
        // application's task gate: reject it so it can never beat
        // a numeric score.
        return std::numeric_limits<double>::lowest();
    }
    // Default fitness: eval the current workspace (which contains
    // the variant code) to bind the function in top_, then probe
    // via the eval primitive.
    //
    // The calling code has already set up the workspace via
    // set-code + typecheck-current before we're called, so
    // eval-current binds the function using workspace flats
    // (safe — no dangling closure pointers).
    //
    // Detect argument count by scanning for (define (fn_name ...))
    int arg_count = 0;
    {
        auto def_pos = src.find("(define (" + fn_name);
        if (def_pos != std::string::npos) {
            auto after_fn = src.find(' ', def_pos);
            if (after_fn != std::string::npos) {
                auto param_start = src.find(' ', after_fn + 1);
                if (param_start != std::string::npos) {
                    auto close_pos = src.find(')', param_start);
                    if (close_pos != std::string::npos) {
                        auto params = src.substr(param_start + 1, close_pos - param_start - 1);
                        if (!params.empty()) {
                            arg_count = 1;
                            for (auto c : params) {
                                if (c == ' ')
                                    ++arg_count;
                            }
                        }
                    }
                }
            }
        }
    }
    // Eval-current to bind functions in top_ (uses workspace flats, safe)
    auto ec_fn = ev.primitives_.lookup("eval-current");
    if (ec_fn) {
        (*ec_fn)({});
    }
    // Probe via eval (function is now bound in top_ from workspace eval)
    // Temporary flats in eval are OK for call expressions — they don't
    // create closures, just look up and apply.
    static const std::int64_t probe_ints[] = {0, 1, -1, 2};
    int total_tests = 0;
    std::vector<std::string> results; // #4267: per-probe classifications
    auto eval_fn = ev.primitives_.lookup("eval");
    // Issue #1718: reuse one string_heap slot for probe sources
    // across try_probe calls (Option C-style fixed slot, not
    // global index 0). Avoids unbounded push_back growth and
    // realloc churn during GA fitness (gen × pop × probes).
    std::size_t probe_slot = std::numeric_limits<std::size_t>::max();
    auto try_probe = [&](const std::string& call_src) {
        ++total_tests;
        {
            // #2651: size check + write share alloc_storage_lock_
            // with every other fiber using this Evaluator's heap.
            std::scoped_lock lock(ev.alloc_storage_lock_);
            if (probe_slot >= ev.string_heap_.size()) {
                probe_slot = ev.string_heap_.mint(call_src);
            } else {
                ev.mutable_string_at(probe_slot) = call_src;
                ev.string_heap_.note_write(probe_slot); // Issue #4548
            }
        }
        if (eval_fn) {
            auto r = (*eval_fn)({make_string(probe_slot)});
            results.push_back(classify_probe(r));
        } else {
            results.push_back("E");
        }
    };
    if (arg_count <= 0) {
        try_probe("(" + fn_name + ")");
    } else if (arg_count == 1) {
        for (auto v : probe_ints) {
            if (total_tests >= 4)
                break;
            try_probe("(" + fn_name + " " + std::to_string(v) + ")");
        }
    } else if (arg_count == 2) {
        for (int i = 0; i < 4 && i + 1 < 4; ++i) {
            try_probe("(" + fn_name + " " + std::to_string(probe_ints[i]) + " " +
                      std::to_string(probe_ints[i + 1]) + ")");
        }
    } else {
        std::string call_src = "(" + fn_name;
        for (int i = 0; i < arg_count; ++i)
            call_src += " 0";
        call_src += ")";
        try_probe(call_src);
    }
    // Issue #4267: semantic-preserving score = baseline-agreement
    // rate, NOT a correctness / task pass rate. The first call
    // (baseline) records the reference probe behavior; variants
    // score by matching it. Length stays a pure tiebreaker: it is
    // added after the agreement term and at < 1.0 can never flip
    // an agreement ordering (steps are 1000/N ≥ 250) — cost is
    // compared only after the agreement gate passes.
    double length_bonus = 1.0 / static_cast<double>(src.size() + 1);
    if (!ref_ready) {
        ref_ready = true;
        ref_arg_count = arg_count;
        ref_results = results;
        return 1000.0 + length_bonus;
    }
    if (arg_count != ref_arg_count || results.size() != ref_results.size())
        return length_bonus; // probe surface changed → not semantic-preserving
    int matches = 0;
    for (std::size_t i = 0; i < results.size(); ++i) {
        if (results[i] == ref_results[i])
            ++matches;
    }
    double agreement =
        total_tests > 0 ? (1000.0 * static_cast<double>(matches) / static_cast<double>(total_tests))
                        : 0.0;
    return agreement + length_bonus;
}
// Issue #5033: synthesize:optimize genetic loop phase.
void RegSplitParts::synth_optimize_evolve(Evaluator& ev, SynthesizeOptimizeState& st) {
    auto& generations = st.generations;
    auto& pop_size = st.pop_size;
    auto& mutation_rate = st.mutation_rate;
    auto& best_code = st.best_code;
    auto& baseline = st.baseline;
    auto& best_fitness = st.best_fitness;
    auto& best_gen = st.best_gen;
    auto& elite = st.elite;
    auto compute_fitness = [&ev, &st](const std::string& src) -> double {
        return RegSplitParts::synth_optimize_compute_fitness(ev, st, src);
    };
    for (int gen = 0; gen < generations; ++gen) {
        for (int p = 0; p < pop_size; ++p) {
            std::string variant = best_code;
            // Apply mutations (Issue #1716: agent_prng, not std::rand)
            for (int m = 0; m < 5; ++m) {
                if (agent_rand_unit() >= mutation_rate)
                    continue;
                // Operator swap
                for (const char* op = "+-*/"; *op; ++op) {
                    auto opos = variant.find(*op);
                    if (opos != std::string::npos && opos > 0) {
                        variant[opos] = "+-*/"[agent_rand_below(4)];
                        break;
                    }
                }
                // Numeric mutation
                auto npos = variant.find_first_of("0123456789");
                if (npos == std::string::npos)
                    break;
                auto nend = variant.find_first_not_of("0123456789", npos);
                if (nend == std::string::npos)
                    nend = variant.size();
                std::string old_n = variant.substr(npos, nend - npos);
                if (old_n.empty())
                    continue;
                int val = std::stoi(old_n);
                val += static_cast<int>(agent_rand_below(kTwentyOne)) - 10;
                if (val < 0)
                    val = 0;
                variant.replace(npos, nend - npos, std::to_string(val));
            }
            // Crossover: text-level or AST-level
            if (!elite.empty() && agent_rand_below(3) == 0) {
                auto& other = elite[agent_rand_below(static_cast<unsigned>(elite.size()))].first;
                // Try AST expression-level crossover via node swapping
                // Use a child workspace and mutate:replace-value
                if (ev.workspace_tree_ && agent_rand_below(2) == 0) {
                    auto* tree = static_cast<aura::compiler::WorkspaceTree*>(ev.workspace_tree_);
                    // Issue #1717: RAII child workspace for AST crossover.
                    WorkspaceSwapGuard guard(ev, *tree, "xover");
                    if (guard.valid()) {
                        // Set variant as current code
                        auto vi = ev.push_string_heap(variant);
                        auto sc_fn = ev.primitives_.lookup("set-code");
                        if (sc_fn) {
                            auto sr = (*sc_fn)({make_string(vi)});
                            if (is_bool(sr) && as_bool(sr)) {
                                // Find LiteralInt nodes and swap value with other variant
                                auto* flat = ev.workspace_flat();
                                for (aura::ast::NodeId nid = 0; nid < (flat ? flat->size() : 0);
                                     ++nid) {
                                    if (agent_rand_below(5) != 0)
                                        continue; // 20% chance per node
                                    auto v = flat->get(nid);
                                    if (v.tag == aura::ast::NodeTag::LiteralInt) {
                                        // Extract a random int from "other"
                                        auto nums = other;
                                        auto npos = nums.find_first_of("0123456789");
                                        if (npos != std::string::npos) {
                                            auto nend = nums.find_first_not_of("0123456789", npos);
                                            if (nend == std::string::npos)
                                                nend = nums.size();
                                            int new_val = std::stoi(nums.substr(npos, nend - npos));
                                            if (new_val >= 0) {
                                                auto rv_fn =
                                                    ev.primitives_.lookup("mutate:replace-value");
                                                if (rv_fn) {
                                                    (*rv_fn)({make_int(nid), make_int(new_val),
                                                              make_string(vi)});
                                                }
                                            }
                                        }
                                        break; // Mutate one node
                                    }
                                }
                                // Typecheck after crossover (Issue #107 part 4: inline)
                                if (true) {
                                    auto tc_r = ev.run_typecheck_no_lock_bool();
                                    if (tc_r) {
                                        // Successful crossover: get the new source
                                        // (use :workspace to read user's set-code'd script,
                                        // not the per-eval source = the surrounding call)
                                        auto src_fn = ev.primitives_.lookup("current-source");
                                        if (src_fn) {
                                            std::uint64_t ws_kw = 0;
                                            bool ws_found = false;
                                            for (; ws_kw < ev.keyword_table_.size(); ++ws_kw) {
                                                if (ev.keyword_table_[ws_kw] == ":workspace") {
                                                    ws_found = true;
                                                    break;
                                                }
                                            }
                                            if (!ws_found) {
                                                ws_kw = ev.intern_keyword_slot(":workspace");
                                            }
                                            auto src = (*src_fn)({types::make_keyword(ws_kw)});
                                            if (is_string(src)) {
                                                auto si = as_string_idx(src);
                                                if (si < ev.string_heap_.size())
                                                    variant = ev.string_at(si);
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    } // guard dtor: restore + delete_child
                } else {
                    // Text-level crossover (fallback)
                    auto b1 = variant.find("(lambda");
                    auto b2 = other.find("(lambda");
                    if (b1 != std::string::npos && b2 != std::string::npos) {
                        auto e1 = variant.find(')', b1);
                        auto e2 = other.find(')', b2);
                        if (e1 != std::string::npos && e2 != std::string::npos && e1 > b1 &&
                            e2 > b2) {
                            auto body1_end = variant.find_last_of(')');
                            auto body2_end = other.find_last_of(')');
                            if (body1_end > b1 && body2_end > b2) {
                                std::string body1 = variant.substr(b1, body1_end - b1 + 1);
                                std::string body2 = other.substr(b2, body2_end - b2 + 1);
                                if (body1 != body2) {
                                    variant = variant.substr(0, b1) + body2 +
                                              variant.substr(body1_end + 1);
                                }
                            }
                        }
                    }
                }
            }
            if (variant == best_code)
                continue;
            // Evaluate in a child workspace (isolation)
            // Use workspace tree if available, otherwise fall back to set-code
            bool evaluated = false;
            double f = 0.0;
            auto sc_fn = ev.primitives_.lookup("set-code");
            if (!sc_fn)
                continue;
            if (ev.workspace_tree_) {
                // Issue #1717: RAII child workspace for isolated evaluate.
                auto* tree = static_cast<aura::compiler::WorkspaceTree*>(ev.workspace_tree_);
                WorkspaceSwapGuard guard(ev, *tree, "evolve-variant");
                if (guard.valid()) {
                    auto vi = ev.push_string_heap(variant);
                    auto sc_r = (*sc_fn)({make_string(vi)});
                    if (is_bool(sc_r) && as_bool(sc_r)) {
                        // Issue #107 part 4: inline typecheck (no lock).
                        // Going through the primitive would re-enter
                        // workspace_mtx_ and deadlock.
                        bool valid = ev.run_typecheck_no_lock_bool();
                        if (valid) {
                            f = compute_fitness(variant);
                            evaluated = true;
                        }
                    }
                } // guard dtor: restore + delete_child
            }
            if (!evaluated) {
                // Fallback: direct set-code
                auto vi = ev.push_string_heap(variant);
                auto sc_r = (*sc_fn)({make_string(vi)});
                if (!is_bool(sc_r) || !as_bool(sc_r))
                    continue;
                // Issue #107 part 4: inline typecheck (no lock).
                // Going through the primitive would re-enter
                // workspace_mtx_ and deadlock.
                bool valid = ev.run_typecheck_no_lock_bool();
                if (!valid)
                    continue;
                f = compute_fitness(variant);
                // Restore
                auto bi = ev.push_string_heap(baseline);
                (*sc_fn)({make_string(bi)});
            }
            if (f > best_fitness) {
                best_fitness = f;
                best_code = variant;
                best_gen = gen + 1;
            }
        }
        // Update elite from this generation
        elite.clear();
        elite.push_back({best_code, best_fitness});
    }
}
// Issue #5033: orch:spawn-agent parsed arguments (shared by the phase parts).
struct SpawnAgentArgs {
    std::string name;
    std::optional<std::uint64_t> cid;
    bool attach_mailbox = true;
    std::size_t high_water = kTwoHundredFiftySix;
    std::uint32_t keepalive_interval_ms = 0;
    std::uint32_t max_no_yield_ms = 0;
    std::optional<std::uint64_t> bp_admit_threshold{};
    std::string bp_scope_id{};
    std::uint32_t producer_bp_budget = 0;
    std::uint32_t mailbox_credit = 0;
    std::uint64_t tenant_id = 0;
    std::uint64_t region_key = 0;
    std::shared_ptr<aura::serve::mf_mailbox::MultiFiberMailbox> prev_mailbox;
};
// Issue #5033: orch:scope-spawn parsed arguments (shared by the phase parts).
struct ScopeSpawnArgs {
    std::string name;
    std::optional<std::uint64_t> cid;
    std::uint32_t keepalive_interval_ms = 0;
    std::uint32_t max_no_yield_ms = 0;
    bool attach_mailbox = true;
    std::size_t high_water = kTwoHundredFiftySix;
    std::optional<std::uint64_t> bp_admit_threshold{};
    std::string bp_scope_id{};
    std::uint32_t producer_bp_budget = 0;
    std::uint32_t mailbox_credit = 0;
    std::uint64_t tenant_id = 0;
    std::string addr_path;
    std::optional<std::int64_t> addr_child;
    std::uint64_t region_key = 0;
    void* scope_ptr = nullptr;
};
// Issue #5033: orch:supervise-batch phase state (parse / watch arm / apply).
struct SuperviseTally {
    std::atomic<std::uint32_t> ok{0};
    std::atomic<std::uint32_t> err{0};
    std::atomic<std::uint32_t> retries{0};
};
struct SuperviseBatchState {
    std::vector<std::uint64_t> cids;
    std::vector<std::uint64_t> region_keys;
    std::uint32_t stall_timeout_ms = 0;
    bool watch_scope = true;
    aura::serve::parallel_orch::FailurePolicy batch =
        aura::serve::parallel_orch::FailurePolicy::CollectAll;
    aura::orch::ResidualReclaimPreference residual = aura::orch::ResidualReclaimPreference::Report;
    std::uint32_t max_retries = 0;
    std::uint32_t retry_backoff_ms = 0;
    aura::orch::WorkflowFailurePolicy w{};
    std::vector<aura::serve::parallel_orch::TaskSpec> tasks;
    std::shared_ptr<SuperviseTally> tally;
    bool skip_mu = false;
};
// Issue #5033: orch:scope-join-all phase state (parse / exec / projection).
struct ScopeJoinAllState {
    void* root_ptr = nullptr;
    std::string addr_path;
    std::optional<std::int64_t> addr_child;
    aura::orch::JoinPolicy policy{};
    std::optional<aura::orch::AgentFailurePolicy> fail_pol;
    bool tree_join = false;
    bool caller_drain = false;
    bool debug_report = false;
    void* scope_ptr = nullptr;
    aura::serve::JoinResult jr{};
    std::vector<std::pair<std::string, std::string>> body_errors;
    std::uint64_t body_ok_n = 0;
    std::uint64_t body_cancelled_n = 0;
    std::uint64_t attempt_errors = 0;
    std::uint64_t auto_wait_us = 0;
    bool any_wait = false;
    bool any_wait_timeout = false;
    std::int64_t reclaimed_n = 0;
    std::int64_t must_wait_n = 0;
    std::int64_t reservation_held_n = 0;
    std::int64_t cleanup_pending_n = 0;
    aura::orch::AgentFailureAction join_fail_effective = aura::orch::AgentFailureAction::Cancel;
    std::uint32_t join_fail_taken = 0;
    std::uint32_t restart_attempted = 0;
    std::uint32_t restart_skipped = 0;
    std::uint32_t restart_ok = 0;
    std::uint32_t restart_denied = 0;
    std::uint32_t restart_exhausted = 0;
    decltype(std::declval<aura::orch::AgentScope&>().last_restart_deny_class()) restart_deny_cls{};
    decltype(std::declval<aura::orch::AgentScope&>().last_sweep_reclaimed_pending()) join_sweep{};
    aura::orch::ScopeIsolationObservation iso_obs{};
    bool tree_settled_now = false;
    bool descendants_live = false;
    bool join_guard_deny = false;
};
// Issue #5033: parallel-intend per-batch shared state (task thunks write here).
struct ParallelIntendShared {
    FiberYieldingGate eval_mu; // Issue #4813
    std::vector<EvalValue> values;
    std::vector<std::string> errors;
    // Issue #2163: per-batch pure accounting (task bodies bump atomics).
    std::atomic<std::uint64_t> pure_unlocked_applies{0};
    std::atomic<std::uint64_t> pure_fallback_locked{0};
    std::atomic<std::uint64_t> pure_contract_violated{0};
    // Issue #2662: batch_force_eval_mu — once a pure task violates the
    // contract under effective force-lock policy (#2838 production
    // default; #2662 host flag / env), subsequent pure tasks in this
    // batch take eval_mu (per-batch).
    std::atomic<bool> batch_force_eval_mu{false};
    // Issue #2838: per-batch effective force-lock-on-violation policy
    // (resolved once at batch start; pure_mode only). Zero cost when
    // !pure_mode (left false).
    bool force_lock_on_violation_policy = false;
    // Issue #3840: RegionConcurrent + production + workspace region
    // concurrency → skip ash->eval_mu for non-zero region_key tasks
    // (same discipline as spawn #3728). Set once after decide_isolation
    // before parallel_intend; Soft / Serialized / BestEffortPure / zero-key
    // stay on the mutex.
    bool region_concurrent_skip_eval_mu = false;
    std::atomic<std::uint64_t> region_unlocked_applies{0};
};
// Issue #5033: parallel-intend parsed batch state (phases share it).
struct ParallelIntendState {
    std::vector<std::uint64_t> region_keys;
    std::vector<std::uint64_t> cone_masks;
    std::vector<std::uint64_t> cids;
    aura::serve::parallel_orch::ParallelPolicy policy{};
    bool pure_mode = false;
    std::shared_ptr<ParallelIntendShared> ash;
    std::vector<aura::serve::parallel_orch::TaskSpec> tasks;
    aura::serve::parallel_orch::BatchResult batch;
    aura::serve::parallel_orch::IsolationDecision iso_decision{};
    bool prod = false;
    bool region_key_missing = false;
};
void register_strategy_primitives(PrimRegistrar add_raw, Evaluator& ev) {
    // Issue #1232 Phase 1: gate intend / strategy primitives with kCapStrategy.
    // Copy (not move) the raw registrar: orch:spawn-agent below registers
    // through add_raw directly (#4017 — see the registration site).
    auto add = [&ev, add_raw](std::string name, PrimFn fn) {
        add_raw(std::move(name),
                PrimFn{[&ev, fn = std::move(fn)](std::span<const EvalValue> a) -> EvalValue {
                    if (ev.sandbox_mode() &&
                        !ev.has_capability(aura::compiler::security::kCapStrategy) &&
                        !ev.has_capability(aura::compiler::security::kCapWildcard)) {
                        ev.bump_capability_denial();
                        return ev.make_refusal_error("capability denied: strategy required");
                    }
                    return fn(a);
                }});
    };
    // Issue #5033: registration order is the original single-function order.
    RegSplitParts::register_intend_primitive(ev, add);
    RegSplitParts::register_intend_history_primitives(ev, add);
    RegSplitParts::register_intend_analytics_primitive(ev, add);
    RegSplitParts::register_strategy_definition_primitives(ev, add);
    RegSplitParts::register_evolve_strategy_primitive(ev, add);
    RegSplitParts::register_parallel_intend_primitive(ev, add);
    RegSplitParts::register_orch_spawn_agent_primitive(ev, add, add_raw);
    RegSplitParts::register_agent_join_primitive(ev, add);
    RegSplitParts::register_agent_wait_reclaimed_primitive(ev, add);
    RegSplitParts::register_scope_spawn_primitive(ev, add);
    RegSplitParts::register_scope_child_primitives(ev, add);
    RegSplitParts::register_scope_watch_primitive(ev, add);
    RegSplitParts::register_scope_join_all_primitives(ev, add);
    RegSplitParts::register_scope_lifecycle_primitives(ev, add);
    RegSplitParts::register_agent_directory_primitives(ev, add);
    RegSplitParts::register_agent_reply_primitive(ev, add);
    RegSplitParts::register_agent_send_primitive(ev, add);
    RegSplitParts::register_agent_recv_primitives(ev, add);
    RegSplitParts::register_orch_workflow_primitives(ev, add);
    RegSplitParts::register_supervise_batch_primitive(ev, add);
    RegSplitParts::register_run_workflow_primitive(ev, add);
    RegSplitParts::register_orch_stats_primitives(ev, add);
    RegSplitParts::register_agent_token_primitives(ev, add);
    RegSplitParts::register_join_via_token_primitive(ev, add);
    // Issue #5006: the five orchestration verbs come last; everything else in
    // this group retires through the #5008 alias window into std/orch. They
    // register through add_raw because they are aliases: the target primitive
    // (fiber:/channel:) already enforces its own capability, and gating the
    // alias on kCapStrategy would deny a plain fiber spawn.
    RegSplitParts::register_orch_verb_primitives(ev, add_raw);
}
// Issue #5033: (intend ...) loop orchestration surface.
template <typename AddFn> void RegSplitParts::register_intend_primitive(Evaluator& ev, AddFn& add) {
    // ── intend — 纯循环管理器 — 纯循环管理器 ────────────────────────────────
    // (intend goal generator-fn verifier-fn [fixer-fn] [max-attempts])
    //
    // 不管理 LLM 调用、不构建 prompt、不做 JSON 解析。
    // 只做循环编排。LLM 交互通过传入的 Aura 函数完成。
    //
    // - generator-fn: (lambda (goal) → code-string)
    // - verifier-fn:  (lambda (code) → "#t" for pass, else error-string)
    // - fixer-fn:     (lambda (code error goal) → new-code-string, optional)
    // - max-attempts: int (optional, default 3)
    add("intend", [&ev](std::span<const EvalValue> a) -> EvalValue {
        // Mark task context so closure bodies are allocated in temp_arena_.
        // Issue #68: depth counter (was bool) for nested intend support.
        int saved_depth = ev.in_task_context_;
        ev.in_task_context_ = saved_depth + 1;
        auto restore = [&] { ev.in_task_context_ = saved_depth; };
        if (a.size() < 3) {
            restore();
            return make_void();
        }
        if (!types::is_string(a[0]) || !types::is_closure(a[1]) || !types::is_closure(a[2])) {
            restore();
            return make_void();
        }
        auto goal = heap_str_from(ev.string_heap_, a[0]);
        auto gen_cid = types::as_closure_id(a[1]); // generator
        auto ver_cid = types::as_closure_id(a[2]); // verifier
        // Issue #63 Phase 3: optional strategy-name (string) as the
        // 3rd-or-4th positional arg. When present, use the strategy's
        // `max_attempts` (overriding the 4th-or-5th positional int).
        // Format: (intend goal gen ver [fixer] [max-attempts]
        //                 :strategy name)  ← keyword form preferred
        std::string strategy_name = "default";
        int max_attempts = 3;
        bool has_fixer = false;
        std::uint64_t fix_cid = 0;
        // Walk remaining positional args; support both (fixer [max])
        // and (fixer max :strategy name) orderings by looking for the
        // :strategy keyword.
        std::size_t i = 3;
        if (i < a.size() && types::is_closure(a[i])) {
            has_fixer = true;
            fix_cid = types::as_closure_id(a[i]);
            ++i;
        }
        if (i < a.size() && types::is_int(a[i])) {
            max_attempts = static_cast<int>(types::as_int(a[i]));
            ++i;
        }
        for (; i + 1 < a.size(); i += 2) {
            std::string k;
            if (types::is_string(a[i])) {
                k = heap_str_from(ev.string_heap_, a[i]);
            } else if (types::is_keyword(a[i])) {
                auto kidx = types::as_keyword_idx(a[i]);
                if (kidx < ev.keyword_table_.size())
                    k = ev.keyword_table_[kidx];
            } else
                continue;
            if (k == ":strategy" && types::is_string(a[i + 1])) {
                strategy_name = heap_str_from(ev.string_heap_, a[i + 1]);
                // Look up the strategy's max_attempts (overrides int arg)
                std::shared_lock<std::shared_mutex> lk(ev.strategies_mtx_);
                for (auto& s : ev.strategies_) {
                    if (s.name == strategy_name) {
                        max_attempts = s.max_attempts;
                        break;
                    }
                }
            }
        }
        if ((has_fixer && a.size() >= 5 && types::is_int(a[4])) ||
            (!has_fixer && a.size() >= 4 && types::is_int(a[3]))) {
            auto idx = has_fixer ? 4 : 3;
            max_attempts = static_cast<int>(types::as_int(a[idx]));
        }
        auto t0 = std::chrono::steady_clock::now();
        ev.timeline_clear();
        ev.timeline_push("start:" + goal);
        std::string current_code_str;
        std::string last_error;
        std::vector<std::string> errors;
        std::vector<std::string> error_types;
        std::vector<std::string> generated_codes;
        std::uint64_t llm_call_count = 0;
        auto classify_error = [](const std::string& err) -> std::string {
            if (err.find("unbound variable") != std::string::npos)
                return "unbound-variable";
            if (err.find("type mismatch") != std::string::npos)
                return "type-mismatch";
            if (err.find("division by zero") != std::string::npos)
                return "div-zero";
            if (err.find("syntax") != std::string::npos ||
                err.find("unbalanced") != std::string::npos)
                return "syntax-error";
            if (err.find("timeout") != std::string::npos)
                return "timeout";
            if (err.find("recursion") != std::string::npos ||
                err.find("stack") != std::string::npos)
                return "recursion-limit";
            if (err.find("bad-code") != std::string::npos)
                return "bad-code";
            if (err.find("verification failed") != std::string::npos)
                return "verification-failed";
            return "other";
        };
        // Call a closure, return string result.
        // Issue #1719: refuse apply_closure on freed ClosureIds (UAF sibling of #1713).
        auto call_fn = [&](std::uint64_t cid,
                           std::initializer_list<types::EvalValue> args) -> std::string {
            if (!agent_cid_live(ev, cid)) {
                agent_note_closure_freed_call(ev);
                ev.timeline_push("attempt:closure-freed:" + std::to_string(cid));
                return {};
            }
            auto opt = ev.apply_closure(cid, args);
            if (!opt)
                return {};
            auto& val = *opt;
            if (types::is_string(val))
                return heap_str_from(ev.string_heap_, val);
            if (types::is_void(val))
                return {};
            if (types::is_int(val))
                return std::to_string(types::as_int(val));
            if (types::is_bool(val))
                return types::as_bool(val) ? "#t" : "#f";
            return {};
        };
        // Issue #1721: reuse fixed string_heap slots for intermediate
        // gen/ver/fix args (goal / code / error). Avoids O(attempts)
        // unbounded push pollution; safer than end-of-loop pop_back under
        // concurrent fibers that also use string_heap_ (Option C refined).
        std::size_t slot_goal = std::numeric_limits<std::size_t>::max();
        std::size_t slot_code = std::numeric_limits<std::size_t>::max();
        std::size_t slot_err = std::numeric_limits<std::size_t>::max();
        auto put_slot = [&](std::size_t& slot, const std::string& s) -> types::EvalValue {
            std::size_t fresh = 0;
            {
                // #2651: reuse-or-append under the heap lock. A bare
                // size()+push_back races a fiber apply on the same
                // monotonic resource.
                std::scoped_lock lock(ev.alloc_storage_lock_);
                if (slot >= ev.string_heap_.size()) {
                    slot = ev.string_heap_.mint(s);
                } else {
                    ev.mutable_string_at(slot) = s;
                    ev.string_heap_.note_write(slot); // Issue #4548
                }
                // Issue #4370: never hand the reused slot to a closure.
                // An equal string already on the heap (not one of the
                // three slots) is the same value, so reuse that index.
                // Otherwise copy out before push_back — pushing the
                // slot's own element would dangle if the heap grows.
                auto is_slot = [&](std::size_t i) {
                    return (slot_goal < ev.string_heap_.size() && i == slot_goal) ||
                           (slot_code < ev.string_heap_.size() && i == slot_code) ||
                           (slot_err < ev.string_heap_.size() && i == slot_err);
                };
                fresh = ev.string_heap_.size();
                for (std::size_t i = 0; i < ev.string_heap_.size(); ++i) {
                    if (!is_slot(i) && ev.string_at(i) == s) {
                        fresh = i;
                        break;
                    }
                }
                if (fresh == ev.string_heap_.size())
                    fresh = ev.string_heap_.mint(std::string(s)); // Issue #4543
            }
            return types::make_string(fresh);
        };
        auto finish_result = [&](std::string result_str) -> EvalValue {
            // Only the final status string is retained on the heap.
            auto rs = ev.push_string_heap(std::move(result_str));
            restore();
            return types::make_string(rs);
        };
        for (int attempt = 1; attempt <= max_attempts; ++attempt) {
            // Issue #1205 Phase 1: GC safepoint on each intend attempt.
            if (auto* fn = aura::gc_hooks::g_arena_safepoint_check.load(std::memory_order_relaxed))
                fn();
            std::string code_str;
            if (attempt == 1 || current_code_str.empty()) {
                code_str = call_fn(gen_cid, {put_slot(slot_goal, goal)});
                llm_call_count++;
                if (code_str.empty()) {
                    ev.timeline_push("attempt_" + std::to_string(attempt) +
                                     ":empty from generator");
                    errors.push_back("empty from generator");
                    error_types.push_back("empty");
                    continue;
                }
            } else {
                if (!has_fixer) {
                    ev.timeline_push("attempt_" + std::to_string(attempt) + ":no fixer, stopping");
                    break;
                }
                code_str =
                    call_fn(fix_cid, {put_slot(slot_code, current_code_str),
                                      put_slot(slot_err, last_error), put_slot(slot_goal, goal)});
                llm_call_count++;
                if (code_str.empty()) {
                    ev.timeline_push("attempt_" + std::to_string(attempt) + ":empty from fixer");
                    errors.push_back("empty from fixer");
                    error_types.push_back("empty");
                    continue;
                }
            }
            generated_codes.push_back(code_str);
            auto ver = call_fn(ver_cid, {put_slot(slot_code, code_str)});
            if (ver.find("#t") == 0) {
                current_code_str = code_str;
                ev.timeline_push("attempt_" + std::to_string(attempt) + ":success");
                auto result = "#(status:\"ok\" goal:\"" + goal +
                              "\" iterations:" + std::to_string(attempt) + ")";
                auto t1 = std::chrono::steady_clock::now();
                auto duration =
                    std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
                Evaluator::IntendRecord rec;
                rec.strategy_name = strategy_name;
                rec.task_desc = goal;
                rec.success = true;
                rec.attempts = attempt;
                rec.errors = errors;
                rec.error_types = error_types;
                rec.generated_codes = generated_codes;
                rec.llm_call_count = llm_call_count;
                rec.llm_tokens = 0;
                rec.duration_ms = static_cast<std::uint64_t>(duration);
                rec.timestamp = static_cast<std::uint64_t>(std::time(nullptr));
                rec.parent_record_id = 0;
                ev.intend_history_push(std::move(rec));
                return finish_result(std::move(result));
            }
            current_code_str = code_str;
            last_error = ver.empty() ? "verification failed" : ver;
            errors.push_back(last_error);
            error_types.push_back(classify_error(last_error));
            ev.timeline_push("attempt_" + std::to_string(attempt) + ":" + last_error);
        }
        auto t1 = std::chrono::steady_clock::now();
        auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
        Evaluator::IntendRecord rec;
        rec.strategy_name = strategy_name;
        rec.task_desc = goal;
        rec.success = false;
        rec.attempts = max_attempts;
        rec.errors = errors;
        rec.error_types = error_types;
        rec.generated_codes = generated_codes;
        rec.llm_call_count = llm_call_count;
        rec.llm_tokens = 0;
        rec.duration_ms = static_cast<std::uint64_t>(duration);
        rec.timestamp = static_cast<std::uint64_t>(std::time(nullptr));
        rec.parent_record_id = 0;
        ev.intend_history_push(std::move(rec));
        auto result = "#(status:\"failed\" goal:\"" + goal +
                      "\" iterations:" + std::to_string(max_attempts) + " last-error:\"" +
                      last_error + "\")";
        ev.timeline_push("failed:" + last_error);
        return finish_result(std::move(result));
    });
}
// Issue #5033: intend-history timeline + workspace-state snapshot.
template <typename AddFn>
void RegSplitParts::register_intend_history_primitives(Evaluator& ev, AddFn& add) {
    // ── intend-history — 查询意图执行时间线 ────────────────────
    add("intend-history", [&ev](const auto&) -> EvalValue {
        // Issue #1720: shared lock while snapshotting timeline.
        std::string result = ev.timeline_snapshot();
        if (result.empty())
            result = "(empty)";
        auto sidx = ev.push_string_heap(result);
        return types::make_string(sidx);
    });
    // Issue #5144: (workspace-state) is retired. The snapshot is the
    // Aura-level ws:state formatter in lib/std/workspace.aura, built from
    // (stats:get "ast:defs") + the intend timeline; its text is unchanged.
}
// Issue #5033: intend-analytics aggregate.
template <typename AddFn>
void RegSplitParts::register_intend_analytics_primitive(Evaluator& ev, AddFn& add) {
    // ── intend-analytics — 聚合 intend 历史数据 ────────────────
    add("intend-analytics", [&ev](std::span<const EvalValue> a) -> EvalValue {
        std::string filter_strategy;
        std::string filter_field;
        std::string filter_value;
        std::size_t arg_idx = 0;
        if (a.size() > arg_idx && types::is_string(a[arg_idx])) {
            filter_strategy = heap_str_from(ev.string_heap_, a[arg_idx]);
            arg_idx++;
        }
        if (a.size() > arg_idx + 2 && types::is_string(a[arg_idx]) &&
            heap_str_from(ev.string_heap_, a[arg_idx]) == ":filter") {
            if (types::is_string(a[arg_idx + 1]))
                filter_field = heap_str_from(ev.string_heap_, a[arg_idx + 1]);
            if (types::is_string(a[arg_idx + 2]))
                filter_value = heap_str_from(ev.string_heap_, a[arg_idx + 2]);
        }
        std::uint64_t total = 0, successes = 0, total_attempts = 0;
        std::uint64_t total_llm_calls = 0, total_duration = 0;
        std::map<std::string, std::uint64_t> error_type_counts;
        std::map<std::string, std::pair<std::uint64_t, std::uint64_t>> task_stats;
        {
            // Issue #1720: snapshot under shared lock then aggregate offline.
            std::shared_lock<std::shared_mutex> lk(ev.intend_history_mtx_);
            for (auto& rec : ev.intend_history_) {
                if (!filter_strategy.empty() && rec.strategy_name != filter_strategy)
                    continue;
                if (!filter_field.empty()) {
                    if (filter_field == "error-type") {
                        bool matches = false;
                        for (auto& et : rec.error_types) {
                            if (et.find(filter_value) != std::string::npos) {
                                matches = true;
                                break;
                            }
                        }
                        if (!matches)
                            continue;
                    } else
                        continue;
                }
                total++;
                if (rec.success)
                    successes++;
                total_attempts += rec.attempts;
                total_llm_calls += rec.llm_call_count;
                total_duration += rec.duration_ms;
                for (auto& et : rec.error_types)
                    error_type_counts[et]++;
                auto key = rec.task_desc.substr(
                    0, std::min<std::size_t>(rec.task_desc.size(), std::size_t{kLiteralVA}));
                auto& ts = task_stats[key];
                ts.second++;
                if (rec.success)
                    ts.first++;
            }
        }
        std::string result = "#(analytics";
        result += " total-runs:" + std::to_string(total);
        result += " success-rate:";
        if (total > 0)
            result += std::to_string(static_cast<double>(successes) / static_cast<double>(total));
        else
            result += "0";
        result += " avg-attempts:";
        if (total > 0)
            result +=
                std::to_string(static_cast<double>(total_attempts) / static_cast<double>(total));
        else
            result += "0";
        result += " total-llm-calls:" + std::to_string(total_llm_calls);
        result += " avg-duration-ms:";
        if (total > 0)
            result += std::to_string(total_duration / total);
        else
            result += "0";
        result += " top-errors:(";
        for (auto& [et, count] : error_type_counts) {
            result += " " + et + ":" + std::to_string(count);
        }
        result += ")";
        result += " by-task:(";
        for (auto& [task, stats] : task_stats) {
            result += " (" + task + " " + std::to_string(stats.first) + "/" +
                      std::to_string(stats.second) + ")";
        }
        result += "))";
        auto sidx = ev.push_string_heap(result);
        return types::make_string(sidx);
    });
}
// Issue #5033: define-strategy / register-strategy! / strategy-field / strategy-set-field! /
// strategy-inspect.
template <typename AddFn>
void RegSplitParts::register_strategy_definition_primitives(Evaluator& ev, AddFn& add) {
    // ── define-strategy — 定义策略 ──────────────────────────
    // Issue #63 Phase 3: accept optional keyword args
    //   :max-attempts <int>     (1..20, default 3)
    //   :temperature <float>   (0.0..1.0, default 0.3)
    //   :sys-prompt-template <str>
    ev.primitives().add_hidden(
        "mw:define-strategy", [&ev](std::span<const EvalValue> a) -> EvalValue {
            if (a.size() < 2 || !types::is_string(a[0]) || !types::is_string(a[1]))
                return make_bool(false);
            auto name = heap_str_from(ev.string_heap_, a[0]);
            auto body = heap_str_from(ev.string_heap_, a[1]);
            // Optional keyword args (pairs from index 2)
            int new_max = 3;
            double new_temp = 0.3;
            std::string new_spt;
            for (std::size_t i = 2; i + 1 < a.size(); i += 2) {
                // Issue #63 Phase 3: keywords come in as a separate EvalValue
                // type, not strings. Resolve both.
                std::string k;
                if (types::is_string(a[i])) {
                    k = heap_str_from(ev.string_heap_, a[i]);
                } else if (types::is_keyword(a[i])) {
                    auto kidx = types::as_keyword_idx(a[i]);
                    if (kidx < ev.keyword_table_.size())
                        k = ev.keyword_table_[kidx];
                } else {
                    continue;
                }
                if (k == ":max-attempts" && types::is_int(a[i + 1])) {
                    int v = static_cast<int>(types::as_int(a[i + 1]));
                    if (v >= 1 && v <= kTwenty)
                        new_max = v;
                } else if (k == ":temperature" &&
                           (types::is_int(a[i + 1]) || types::is_float(a[i + 1]))) {
                    double v = types::is_float(a[i + 1])
                                   ? types::as_float(a[i + 1])
                                   : static_cast<double>(types::as_int(a[i + 1]));
                    if (v >= 0.0 && v <= 1.0)
                        new_temp = v;
                } else if (k == ":sys-prompt-template" && types::is_string(a[i + 1])) {
                    new_spt = heap_str_from(ev.string_heap_, a[i + 1]);
                }
            }
            {
                // Issue #1720 / #1722: unique lock for strategies_ mutate.
                std::unique_lock<std::shared_mutex> lk(ev.strategies_mtx_);
                for (auto& s : ev.strategies_) {
                    if (s.name == name) {
                        s.body = body;
                        s.max_attempts = new_max;
                        s.temperature = new_temp;
                        s.sys_prompt_template = new_spt;
                        return make_bool(true);
                    }
                }
                ev.strategies_.push_back({name, body, new_max, new_temp, new_spt, 0, ""});
            }
            return make_bool(true);
        });
    // ── register-strategy! — 注册/更新策略 ──────────────
    add("register-strategy!", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.size() < 2 || !types::is_string(a[0]) || !types::is_string(a[1]))
            return make_bool(false);
        auto name = heap_str_from(ev.string_heap_, a[0]);
        auto body = heap_str_from(ev.string_heap_, a[1]);
        {
            std::unique_lock<std::shared_mutex> lk(ev.strategies_mtx_); // #1720/#1722
            for (auto& s : ev.strategies_) {
                if (s.name == name) {
                    s.body = body;
                    return make_bool(true);
                }
            }
            ev.strategies_.push_back({name, body, 3, 0.3, "", 0, ""});
        }
        return make_bool(true);
    });
    // ── strategy-field — 读取策略字段 ──────────────────────
    // Issue #63 Phase 3: support tunable fields beyond 'body'.
    add("strategy-field", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.size() < 2 || !types::is_string(a[0]) || !types::is_string(a[1]))
            return make_void();
        auto name = heap_str_from(ev.string_heap_, a[0]);
        auto field = heap_str_from(ev.string_heap_, a[1]);
        std::shared_lock<std::shared_mutex> lk(ev.strategies_mtx_); // #1720/#1722
        for (auto& s : ev.strategies_) {
            if (s.name != name)
                continue;
            if (field == "body") {
                auto sid = ev.push_string_heap(s.body);
                return types::make_string(sid);
            }
            if (field == "max-attempts") {
                return types::make_int(s.max_attempts);
            }
            if (field == "temperature") {
                return types::make_float(s.temperature);
            }
            if (field == "sys-prompt-template") {
                auto sid = ev.push_string_heap(s.sys_prompt_template);
                return types::make_string(sid);
            }
            if (field == "evolution") {
                return types::make_int(s.evolution);
            }
            if (field == "parent") {
                auto sid = ev.push_string_heap(s.parent);
                return types::make_string(sid);
            }
        }
        return make_void();
    });
    // ── strategy-set-field! — 修改策略字段（白名单）───────────
    // Whitelist + range checks per e4_evolvable_strategies.md §1.
    add("strategy-set-field!", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.size() < 3 || !types::is_string(a[0]) || !types::is_string(a[1]))
            return make_bool(false);
        auto field = heap_str_from(ev.string_heap_, a[1]);
        auto name = heap_str_from(ev.string_heap_, a[0]);
        std::unique_lock<std::shared_mutex> lk(ev.strategies_mtx_); // #1720/#1722
        for (auto& s : ev.strategies_) {
            if (s.name != name)
                continue;
            if (field == "body" && types::is_string(a[2])) {
                s.body = heap_str_from(ev.string_heap_, a[2]);
                return make_bool(true);
            }
            if (field == "max-attempts" && types::is_int(a[2])) {
                int v = static_cast<int>(types::as_int(a[2]));
                if (v < 1 || v > kTwenty)
                    return make_bool(false);
                s.max_attempts = v;
                return make_bool(true);
            }
            if (field == "temperature" && (types::is_int(a[2]) || types::is_float(a[2]))) {
                double v = types::is_float(a[2]) ? types::as_float(a[2])
                                                 : static_cast<double>(types::as_int(a[2]));
                if (v < 0.0 || v > 1.0)
                    return make_bool(false);
                s.temperature = v;
                return make_bool(true);
            }
            if (field == "sys-prompt-template" && types::is_string(a[2])) {
                s.sys_prompt_template = heap_str_from(ev.string_heap_, a[2]);
                return make_bool(true);
            }
            // name / evolution / parent are read-only
            return make_bool(false);
        }
        return make_bool(false);
    });
    // ── strategy-inspect — 一键检视 ────────────────────────
    // Issue #63 Phase 3: show all tunable fields + read-only metadata.
    add("strategy-inspect", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty() || !types::is_string(a[0]))
            return make_void();
        auto name = heap_str_from(ev.string_heap_, a[0]);
        std::shared_lock<std::shared_mutex> lk(ev.strategies_mtx_); // #1720/#1722
        for (auto& s : ev.strategies_) {
            if (s.name == name) {
                std::string result = "#(strategy-inspect";
                result += " name:\"" + s.name + "\"";
                result += " body:\"" + s.body + "\"";
                result += " max-attempts:" + std::to_string(s.max_attempts);
                result += " temperature:" + std::to_string(s.temperature);
                result += " evolution:" + std::to_string(s.evolution);
                result += " parent:\"" + s.parent + "\"";
                result += ")";
                auto sid = ev.push_string_heap(result);
                return types::make_string(sid);
            }
        }
        return make_void();
    });
}
// Issue #5033: evolve-strategy tuning heuristic.
template <typename AddFn>
void RegSplitParts::register_evolve_strategy_primitive(Evaluator& ev, AddFn& add) {
    // ── evolve-strategy — 基于 intend-analytics 自动调优策略 ────
    // Issue #63 Phase 3. Was registered in type_checker_impl.cpp but
    // never implemented as a runtime primitive. Implements the
    // heuristics from e4_evolvable_strategies.md §3:
    //
    //   - success-rate < 50% AND avg-attempts = max-attempts
    //       → ↑ max-attempts (add 2, capped at 20)
    //   - success-rate > 90% AND avg-attempts < 1.5
    //       → ↓ max-attempts (sub 1, floored at 1)
    //   - top-error is "unbound-variable" (≥ 2 occurrences)
    //       → sys-prompt-template += "Do NOT use undefined variables.\n"
    //   - top-error is "type-mismatch" (≥ 2 occurrences)
    //       → sys-prompt-template += "Use (check x : Type) before ops.\n"
    //   - top-error is "syntax-error" (≥ 2 occurrences)
    //       → sys-prompt-template += "Check parentheses carefully.\n"
    //
    // Returns the new strategy name (e.g. "adaptive-v2"). The original
    // strategy is left untouched (E4 §3 "保留旧版本 + 探索/利用平衡").
    //
    // Args:
    //   (evolve-strategy <strategy-name>)
    //   (evolve-strategy <strategy-name> <analytics-string>)
    add("evolve-strategy", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty() || !types::is_string(a[0]))
            return make_void();
        auto name = heap_str_from(ev.string_heap_, a[0]);
        // Find the source strategy (copy under lock — #1720/#1722)
        Evaluator::StrategyDef src_copy;
        bool found_src = false;
        {
            std::shared_lock<std::shared_mutex> lk(ev.strategies_mtx_);
            for (auto& s : ev.strategies_) {
                if (s.name == name) {
                    src_copy = s;
                    found_src = true;
                    break;
                }
            }
        }
        if (!found_src)
            return make_void();
        const Evaluator::StrategyDef* src = &src_copy;
        // Get analytics: either passed as 2nd arg, or call
        // intend-analytics ourselves on this strategy.
        std::string analytics;
        if (a.size() >= 2 && types::is_string(a[1])) {
            analytics = heap_str_from(ev.string_heap_, a[1]);
        } else {
            auto prim = ev.primitives_.lookup("intend-analytics");
            if (prim) {
                auto sid = ev.push_string_heap(name);
                auto res = (*prim)({types::make_string(sid)});
                if (types::is_string(res))
                    analytics = heap_str_from(ev.string_heap_, res);
            }
        }
        // Parse key fields out of the analytics s-expression.
        // Format: #(analytics total-runs:N success-rate:X avg-attempts:Y
        //          total-llm-calls:N avg-duration-ms:N top-errors:( k:n ...)
        //          by-task:( ... ))
        // Issue #1723: track paren depth so nested values like
        // top-errors:( a:1 (nested) ) are not truncated at the first ')'.
        auto find_after = [](const std::string& s, const std::string& key) -> std::string {
            auto p = s.find(key);
            if (p == std::string::npos)
                return {};
            p += key.size();
            // skip ':' and spaces
            while (p < s.size() && (s[p] == ':' || s[p] == ' '))
                ++p;
            auto start = p;
            int depth = 0;
            while (p < s.size()) {
                if (s[p] == '(') {
                    ++depth;
                } else if (s[p] == ')') {
                    if (depth == 0)
                        break; // end of value at outer ')'
                    --depth;
                } else if (s[p] == ' ' && depth == 0) {
                    break; // end of atom at top-level space
                }
                ++p;
            }
            return s.substr(start, p - start);
        };
        double success_rate = 0.0;
        double avg_attempts = 0.0;
        // Issue #1724: narrow catch + metric (was silent catch(...)).
        // Keep defaults on malformed analytics — evolve is best-effort.
        try {
            auto sr = find_after(analytics, "success-rate");
            if (!sr.empty())
                success_rate = std::stod(sr);
            auto aa = find_after(analytics, "avg-attempts");
            if (!aa.empty())
                avg_attempts = std::stod(aa);
        } catch (const std::exception& e) {
            if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
                m->agent_evolve_analytics_parse_failures.fetch_add(1, std::memory_order_relaxed);
#ifdef AURA_DEBUG_INTEND
            std::fprintf(stderr, "evolve-strategy analytics parse failure: %s\n", e.what());
#else
            (void)e;
#endif
        }
        // Parse top-errors: walk "(k1:n1 k2:n2 ...)" inside top-errors:(...)
        // Issue #1723: match the closing ')' by paren depth, not first ')'.
        std::map<std::string, int> top_errors;
        auto te_pos = analytics.find("top-errors:(");
        if (te_pos != std::string::npos) {
            auto content = te_pos + std::string("top-errors:(").size();
            int te_depth = 1;
            auto te_end = content;
            while (te_end < analytics.size() && te_depth > 0) {
                if (analytics[te_end] == '(')
                    ++te_depth;
                else if (analytics[te_end] == ')')
                    --te_depth;
                if (te_depth > 0)
                    ++te_end;
            }
            if (te_depth == 0) {
                // Interior only (exclude the "top-errors:(" label — Issue #1724).
                auto te = analytics.substr(content, te_end - content);
                std::size_t i = 0;
                while (i < te.size()) {
                    // find pattern "k:n"
                    while (i < te.size() && (te[i] == ' ' || te[i] == '('))
                        ++i;
                    auto kstart = i;
                    while (i < te.size() && te[i] != ':')
                        ++i;
                    if (i >= te.size())
                        break;
                    auto k = te.substr(kstart, i - kstart);
                    ++i; // skip ':'
                    auto nstart = i;
                    while (i < te.size() && te[i] != ' ' && te[i] != ')')
                        ++i;
                    try {
                        top_errors[k] = std::stoi(te.substr(nstart, i - nstart));
                    } catch (const std::exception&) {
                        // Issue #1724 / #1725: top-errors stoi failure — keep
                        // slot default + bump analytics parse metric
                        // (best-effort telemetry; not user input).
                        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
                            m->agent_evolve_analytics_parse_failures.fetch_add(
                                1, std::memory_order_relaxed);
                    }
                }
            }
        }
        // Build new strategy (preserve old, copy with bumped fields)
        Evaluator::StrategyDef evolved;
        evolved.name = src->name + "-v" + std::to_string(src->evolution + 1);
        evolved.body = src->body;
        evolved.max_attempts = src->max_attempts;
        evolved.temperature = src->temperature;
        evolved.sys_prompt_template = src->sys_prompt_template;
        evolved.evolution = src->evolution + 1;
        evolved.parent = src->name;
        std::string reason;
        if (success_rate < 0.5 && avg_attempts >= static_cast<double>(src->max_attempts)) {
            int bumped = std::min(kTwenty, src->max_attempts + 2);
            evolved.max_attempts = bumped;
            reason = "success-rate " + std::to_string(success_rate).substr(0, 4) +
                     " < 0.5 with avg-attempts=" + std::to_string(static_cast<int>(avg_attempts)) +
                     " = max-attempts; bumped " + std::to_string(src->max_attempts) + " → " +
                     std::to_string(bumped);
        } else if (success_rate > 0.9 && avg_attempts < 1.5) {
            int lowered = std::max(1, src->max_attempts - 1);
            evolved.max_attempts = lowered;
            reason = "success-rate > 0.9 with avg-attempts < 1.5; lowered " +
                     std::to_string(src->max_attempts) + " → " + std::to_string(lowered);
        }
        // Add sys-prompt-template hints based on top errors
        auto append_hint = [&](const std::string& key, const std::string& hint) {
            auto it = top_errors.find(key);
            if (it != top_errors.end() && it->second >= 2) {
                evolved.sys_prompt_template += hint;
                if (!reason.empty())
                    reason += "; ";
                reason += "appended hint for " + key;
            }
        };
        append_hint("unbound-variable", "\nDo NOT use undefined variables.");
        append_hint("type-mismatch", "\nUse (check x : Type) before operations.");
        append_hint("div-zero", "\nGuard division with (if (= d 0) ...).");
        append_hint("syntax-error", "\nCheck parentheses carefully.");
        if (reason.empty())
            reason = "no heuristics matched; clone unchanged";
        ev.timeline_push("evolve:" + evolved.name + " from " + src->name + " (" + reason + ")");
        // Insert into ev.strategies_ (avoid name collision: bump suffix).
        // Issue #1726: cap iterations — unbounded for(;;) can hang if
        // strategies_ is stuffed with every base + "-N" variant.
        {
            std::unique_lock<std::shared_mutex> lk(ev.strategies_mtx_); // #1720/#1722
            const std::string base_name = evolved.name;
            std::string final_name = base_name;
            constexpr int kMaxNameCollisions = 10000;
            bool found_slot = false;
            for (int attempt = 0; attempt < kMaxNameCollisions; ++attempt) {
                bool taken = false;
                for (auto& s : ev.strategies_) {
                    if (s.name == final_name) {
                        taken = true;
                        break;
                    }
                }
                if (!taken) {
                    found_slot = true;
                    break;
                }
                // base, base-2, base-3, ...
                final_name = base_name + "-" + std::to_string(attempt + 2);
            }
            if (!found_slot) {
                if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
                    m->agent_evolve_name_collision_exhausted.fetch_add(1,
                                                                       std::memory_order_relaxed);
                return make_void(); // give up rather than hang
            }
            evolved.name = final_name;
            ev.strategies_.push_back(evolved);
        }
        auto sid = ev.push_string_heap(evolved.name);
        return types::make_string(sid);
    });
}
// Issue #5033: (parallel-intend tasks ...) batch admit + join.
template <typename AddFn>
void RegSplitParts::register_parallel_intend_primitive(Evaluator& ev, AddFn& add) {
    // ── parallel-intend — Issue #1587: Aura surface for parallel_orch (#1586) ──
    //
    // (parallel-intend tasks
    //    [:max-concurrency n] [:timeout-ms ms] [:fail-fast bool] [:collect-errors bool]
    //    [:pure bool] …)   ; Issue #2163 — default pure=#f (eval-serialized=#t)
    //
    // tasks: vector or list of 0-arg closures (thunks).
    // Returns a hash:
    //   status, ok-count, err-count, aborted-count, wait-us, results
    // where results is a vector of per-task hashes {ok, index, value|error}.
    //
    // Wires to aura::serve::parallel_orch::parallel_intend (Fiber::join +
    // concurrency gate). Default: apply_closure serialized via eval_mu.
    // :pure #t (Issue #2163): skip eval_mu for known-pure thunks; mutating
    // thunks fail with pure-contract-violated (or force-lock + metric).
    add("parallel-intend", [&ev](std::span<const EvalValue> a) -> EvalValue {
        ParallelIntendState st;
        if (auto err = RegSplitParts::parallel_intend_parse(ev, st, a))
            return *err;
        if (auto err = RegSplitParts::parallel_intend_admit(ev, st))
            return *err;
        RegSplitParts::parallel_intend_tasks(ev, st);
        if (auto err = RegSplitParts::parallel_intend_join(ev, st))
            return *err;
        return RegSplitParts::parallel_intend_result(ev, st);
    });
}
// Issue #5033: parallel-intend argument / policy parse phase.
std::optional<EvalValue> RegSplitParts::parallel_intend_parse(Evaluator& ev,
                                                              ParallelIntendState& st,
                                                              std::span<const EvalValue> a) {
    auto heap_str = [&](const EvalValue& v) -> std::string {
        if (types::is_string(v))
            return heap_str_from(ev.string_heap_, v);
        if (types::is_keyword(v)) {
            auto kidx = types::as_keyword_idx(v);
            if (kidx < ev.keyword_table_.size())
                return ev.keyword_table_[kidx];
        }
        return {};
    };
    if (a.empty()) {
        return make_primitive_error(ev.string_heap_, ev.error_values_,
                                    "parallel-intend: usage (parallel-intend tasks ...)",
                                    ev.primitive_error_counter_ptr());
    }
    // Issue #2746: optional :region-keys vector of ints, same length as
    // tasks (or prefix; missing → 0). Paired into TaskSpec.region_key.
    std::vector<std::uint64_t> region_keys;
    // Issue #2760: optional :cone-masks vector of ints (ImpactScope /
    // dirty-bit packed masks) for #2754/#2757 mask-AND concurrent admit
    // when keys collide or are zero. Paired into TaskSpec.cone_mask.
    std::vector<std::uint64_t> cone_masks;
    // Collect 0-arg closure ids from vector or list.
    std::vector<std::uint64_t> cids;
    if (types::is_vector(a[0])) {
        auto vidx = types::as_vector_idx(a[0]);
        if (vidx >= ev.vector_heap_.size()) {
            return make_primitive_error(ev.string_heap_, ev.error_values_,
                                        "parallel-intend: bad vector",
                                        ev.primitive_error_counter_ptr());
        }
        for (auto& e : ev.vector_slot(VectorSlotId::from_size(vidx))) {
            if (!types::is_closure(e)) {
                return make_primitive_error(ev.string_heap_, ev.error_values_,
                                            "parallel-intend: tasks must be closures",
                                            ev.primitive_error_counter_ptr());
            }
            cids.push_back(types::as_closure_id(e));
        }
    } else if (types::is_pair(a[0]) || types::is_void(a[0])) {
        EvalValue cur = a[0];
        while (types::is_pair(cur)) {
            auto pidx = types::as_pair_idx(cur);
            if (pidx >= ev.pairs_.size())
                break;
            auto e = ev.pairs_.load_car(PairSlotId::from_size(pidx));
            if (!types::is_closure(e)) {
                return make_primitive_error(ev.string_heap_, ev.error_values_,
                                            "parallel-intend: tasks must be closures",
                                            ev.primitive_error_counter_ptr());
            }
            cids.push_back(types::as_closure_id(e));
            cur = ev.pairs_.load_cdr(PairSlotId::from_size(pidx));
        }
    } else {
        return make_primitive_error(ev.string_heap_, ev.error_values_,
                                    "parallel-intend: tasks must be vector or list",
                                    ev.primitive_error_counter_ptr());
    }
    using aura::serve::parallel_orch::ParallelPolicy;
    ParallelPolicy policy{};
    // Issue #2163: default pure=#f → eval_mu serialization (AC1).
    bool pure_mode = false;
    // Keyword / optional positional policy args after tasks.
    for (std::size_t i = 1; i < a.size();) {
        if (i + 1 < a.size() && (types::is_string(a[i]) || types::is_keyword(a[i]))) {
            auto k = heap_str(a[i]);
            // Normalize ":max-concurrency" / "max-concurrency" forms.
            while (!k.empty() && k[0] == ':')
                k = k.substr(1);
            auto& val = a[i + 1];
            if ((k == "max-concurrency" || k == "max_concurrency") && types::is_int(val)) {
                policy.max_concurrency =
                    static_cast<std::uint32_t>(std::max<std::int64_t>(1, types::as_int(val)));
            } else if ((k == "timeout-ms" || k == "timeout_ms") && types::is_int(val)) {
                policy.timeout_ms =
                    static_cast<std::uint32_t>(std::max<std::int64_t>(0, types::as_int(val)));
            } else if ((k == "fail-fast" || k == "fail_fast") && types::is_bool(val)) {
                policy.fail_fast = types::as_bool(val);
            } else if ((k == "collect-errors" || k == "collect_errors") && types::is_bool(val)) {
                policy.collect_errors = types::as_bool(val);
            } else if (k == "pure" && types::is_bool(val)) {
                // Issue #2163 Phase A/B: optional pure path.
                pure_mode = types::as_bool(val);
            } else if ((k == "max-retries" || k == "max_retries") && types::is_int(val)) {
                // Issue #2007 RetryN
                policy.max_retries =
                    static_cast<std::uint32_t>(std::max<std::int64_t>(0, types::as_int(val)));
                policy.failure_policy = aura::serve::parallel_orch::FailurePolicy::RetryN;
            } else if ((k == "consecutive-fail-limit" || k == "consecutive_fail_limit") &&
                       types::is_int(val)) {
                // Issue #2007 CircuitBreaker
                policy.consecutive_fail_limit =
                    static_cast<std::uint32_t>(std::max<std::int64_t>(1, types::as_int(val)));
                policy.failure_policy = aura::serve::parallel_orch::FailurePolicy::CircuitBreaker;
            } else if ((k == "retry-backoff-ms" || k == "retry_backoff_ms") && types::is_int(val)) {
                policy.retry_backoff_ms =
                    static_cast<std::uint32_t>(std::max<std::int64_t>(0, types::as_int(val)));
            } else if ((k == "failure-policy" || k == "failure_policy") &&
                       (types::is_string(val) || types::is_keyword(val))) {
                auto v = heap_str(val);
                while (!v.empty() && v[0] == ':')
                    v = v.substr(1);
                using FP = aura::serve::parallel_orch::FailurePolicy;
                if (v == "fail-fast" || v == "fail_fast")
                    policy.failure_policy = FP::FailFast;
                else if (v == "collect-all" || v == "collect_all")
                    policy.failure_policy = FP::CollectAll;
                else if (v == "retry-n" || v == "retry_n" || v == "retry")
                    policy.failure_policy = FP::RetryN;
                else if (v == "circuit-breaker" || v == "circuit_breaker" || v == "circuit")
                    policy.failure_policy = FP::CircuitBreaker;
            } else if ((k == "workflow" || k == "workflow-policy" || k == "workflow_policy") &&
                       types::is_hash(val)) {
                // Issue #2843: apply orch:compose-workflow hash projection
                // onto ParallelPolicy (no switch-table reimplementation).
                auto hidx = types::as_hash_idx(val);
                std::scoped_lock hlock(ev.hash_tables_mutex());
                if (hidx < g_hash_tables.size() && g_hash_tables[hidx]) {
                    auto* ht = g_hash_tables[hidx];
                    auto meta = ht->metadata();
                    auto keys = ht->keys();
                    auto vals = ht->values();
                    auto hcap = ht->capacity;
                    auto key_str = [&](EvalValue kv) -> std::string {
                        if (types::is_string(kv))
                            return heap_str_from(ev.string_heap_, kv);
                        return {};
                    };
                    for (std::size_t si = 0; si < hcap; ++si) {
                        // Issue #4612: a deleted slot (tombstone) is not a live key.
                        if (!::aura::compiler::hash::hash_slot_is_live(meta[si]))
                            continue;
                        EvalValue ke{};
                        ke.val = keys[si];
                        EvalValue ve{};
                        ve.val = vals[si];
                        auto ks = key_str(ke);
                        using FP = aura::serve::parallel_orch::FailurePolicy;
                        if ((ks == "failure-policy" || ks == "batch-policy") &&
                            types::is_string(ve)) {
                            auto v = heap_str_from(ev.string_heap_, ve);
                            if (v == "fail-fast")
                                policy.failure_policy = FP::FailFast;
                            else if (v == "collect-all")
                                policy.failure_policy = FP::CollectAll;
                            else if (v == "retry-n")
                                policy.failure_policy = FP::RetryN;
                            else if (v == "circuit-breaker")
                                policy.failure_policy = FP::CircuitBreaker;
                        } else if (ks == "max-retries" && types::is_int(ve)) {
                            policy.max_retries = static_cast<std::uint32_t>(
                                std::max<std::int64_t>(0, types::as_int(ve)));
                        } else if (ks == "consecutive-fail-limit" && types::is_int(ve)) {
                            policy.consecutive_fail_limit = static_cast<std::uint32_t>(
                                std::max<std::int64_t>(1, types::as_int(ve)));
                        } else if (ks == "retry-backoff-ms" && types::is_int(ve)) {
                            policy.retry_backoff_ms = static_cast<std::uint32_t>(
                                std::max<std::int64_t>(0, types::as_int(ve)));
                        } else if (ks == "fail-fast" && types::is_bool(ve)) {
                            policy.fail_fast = types::as_bool(ve);
                        }
                    }
                }
            } else if ((k == "region-keys" || k == "region_keys") && types::is_vector(val)) {
                // Issue #2746: per-task region keys for #2724 concurrent admit.
                auto rvidx = types::as_vector_idx(val);
                if (rvidx < ev.vector_heap_.size()) {
                    region_keys.clear();
                    for (auto& e : ev.vector_slot(VectorSlotId::from_size(rvidx))) {
                        if (types::is_int(e))
                            region_keys.push_back(static_cast<std::uint64_t>(
                                std::max<std::int64_t>(0, types::as_int(e))));
                        else
                            region_keys.push_back(0);
                    }
                }
            } else if ((k == "cone-masks" || k == "cone_masks") && types::is_vector(val)) {
                // Issue #2760: per-task ImpactScope / dirty-bit cone masks
                // for #2754/#2757 mask-AND when keys collide or are zero.
                auto cvidx = types::as_vector_idx(val);
                if (cvidx < ev.vector_heap_.size()) {
                    cone_masks.clear();
                    for (auto& e : ev.vector_slot(VectorSlotId::from_size(cvidx))) {
                        if (types::is_int(e))
                            cone_masks.push_back(static_cast<std::uint64_t>(
                                std::max<std::int64_t>(0, types::as_int(e))));
                        else
                            cone_masks.push_back(0);
                    }
                }
            }
            i += 2;
            continue;
        }
        // Positional: max-concurrency, timeout-ms, fail-fast
        if (types::is_int(a[i]) && i == 1) {
            policy.max_concurrency =
                static_cast<std::uint32_t>(std::max<std::int64_t>(1, types::as_int(a[i])));
            ++i;
            continue;
        }
        if (types::is_int(a[i]) && i == 2) {
            policy.timeout_ms =
                static_cast<std::uint32_t>(std::max<std::int64_t>(0, types::as_int(a[i])));
            ++i;
            continue;
        }
        if (types::is_bool(a[i]) && i == 3) {
            policy.fail_fast = types::as_bool(a[i]);
            ++i;
            continue;
        }
        ++i;
    }
    if (!aura::serve::parallel_orch::validate_policy(policy)) {
        return make_primitive_error(ev.string_heap_, ev.error_values_,
                                    "parallel-intend: invalid policy",
                                    ev.primitive_error_counter_ptr());
    }
    st.region_keys = std::move(region_keys);
    st.cone_masks = std::move(cone_masks);
    st.cids = std::move(cids);
    st.policy = policy;
    st.pure_mode = pure_mode;
    return std::nullopt;
}
// Issue #5033: parallel-intend security-schedule gate + empty-batch phase.
std::optional<EvalValue> RegSplitParts::parallel_intend_admit(Evaluator& ev,
                                                              ParallelIntendState& st) {
    auto& cids = st.cids;
    auto build_hash = [&ev](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
        return RegSplitParts::parallel_intend_build_hash(ev, kv);
    };
    // Issue #2660: security-schedule-gate once per batch admit
    // (before the unlocked/locked apply batch). Same gate pattern as
    // MutationBoundaryGuard::try_acquire — production hard-rejects
    // with structured AdmissionRejected: security-schedule:<reason>;
    // soft / sandbox=off stays observe-only (metric-only, no deny).
    // Counters always bump via evaluate_security_schedule.
    // Issue #3938: pass the caller's mailbox bp_scope_id (spawn
    // already does this at preflight, #3932). Host-thread / no
    // fiber keeps the empty process sample.
    {
        const auto prod = aura::compiler::typed_audit::production_defaults_active();
        // Issue #4639: resolve the scope through the shared caller-scope
        // resolver. The mailbox-only lookup lost the scope once the
        // agent body ended (it detaches its mailbox and the fiber's
        // primary-mailbox back-pointer is cleared with it, #3369), so
        // the gate fell back to the PROCESS sample and a sibling
        // scope's starve throttle denied this caller. The resolver
        // keeps the caller's own scope (fiber id -> agent mailbox) so
        // scope B samples scope B.
        const std::string intend_scope = aura::orch::caller_bp_scope_id();
        const auto in = aura::orch::make_security_schedule_input_live(
            ev.effect_sandbox_mode(), prod, /*soft_mode=*/!prod, intend_scope);
        if (auto reason = aura::orch::admit_security_schedule(in); reason.has_value()) {
            return make_primitive_error(ev.string_heap_, ev.error_values_, *reason,
                                        ev.primitive_error_counter_ptr());
        }
    }
    if (cids.empty()) {
        std::vector<std::pair<std::string, EvalValue>> kv = {
            {"status",
             [&] {
                 auto sidx = ev.push_string_heap("ok");
                 return make_string(sidx);
             }()},
            {"ok-count", make_int(0)},
            {"err-count", make_int(0)},
            {"aborted-count", make_int(0)},
            {"wait-us", make_int(0)},
            {"results",
             [&] {
                 auto vidx = ev.vector_heap_.size();
                 ev.vector_heap_.push_back({});
                 return make_vector(vidx);
             }()},
            {"schema", make_int(kLiteralWA)},
        };
        return build_hash(kv);
    }
    return std::nullopt;
}
// Issue #5033: parallel-intend task thunk build phase.
void RegSplitParts::parallel_intend_tasks(Evaluator& ev, ParallelIntendState& st) {
    auto& cids = st.cids;
    auto& region_keys = st.region_keys;
    auto& cone_masks = st.cone_masks;
    auto& pure_mode = st.pure_mode;
    auto& ash = st.ash;
    ash = std::make_shared<ParallelIntendShared>();
    ash->values.assign(cids.size(), make_void());
    ash->errors.assign(cids.size(), {});
    // Issue #2838: resolve effective force-lock policy once per pure
    // batch (zero cost on :pure #f — short-circuit). Bump default-
    // applied counter when production injects the default.
    if (pure_mode) {
        const bool host_flag =
            aura::orch::g_orch_module_stats.parallel_intend_force_lock_on_violation.load(
                std::memory_order_relaxed);
        const bool prod = aura::compiler::typed_audit::production_defaults_active();
        const char* sb = ::aura::config::raw(::aura::config::Key::AURA_SANDBOX);
        const bool dev_off = sb && *sb && std::string_view(sb) == "off";
        const auto d =
            aura::orch::resolve_parallel_intend_force_lock_on_violation(host_flag, prod, dev_off);
        ash->force_lock_on_violation_policy = d.effective;
        if (d.default_applied) {
            aura::orch::g_orch_module_stats.parallel_intend_force_lock_default_applied_total
                .fetch_add(1, std::memory_order_relaxed);
        }
    }
    std::vector<aura::serve::parallel_orch::TaskSpec> tasks;
    tasks.reserve(cids.size());
    // Issue #5641: a batch task's closure id is a value this batch owns, but
    // (gc-heap) in a sibling task sweeps closures from the collecting thread's
    // roots only. A task that had not entered apply_closure yet then lost its
    // id and failed as "closure-freed". Root every id for the whole batch the
    // same way fiber:spawn roots its body closure (#4698 / #5099); the guard
    // lives in the task lambdas and releases after the batch returns.
    struct BatchClosurePins {
        void* ev = nullptr;
        std::vector<std::uint64_t> ids;
        ~BatchClosurePins() {
            for (auto id : ids)
                aura_fiber_release_pending_closure(ev, id);
        }
    };
    auto closure_pins = std::make_shared<BatchClosurePins>();
    closure_pins->ev = &ev;
    closure_pins->ids.reserve(cids.size());
    for (const auto cid : cids) {
        if (cid != 0)
            closure_pins->ids.push_back(aura_fiber_root_pending_closure(&ev, cid));
    }
    // Issue #4383: a spawn body already inside gate_spawn_apply_region
    // re-enters parallel-intend on this thread. Workers must not take
    // agent_apply_mu_ again; the outer hold still excludes other agents.
    const int caller_apply_hold = effective_agent_apply_hold();
    for (std::size_t i = 0; i < cids.size(); ++i) {
        const auto cid = cids[i];
        const std::uint64_t rkey = (i < region_keys.size()) ? region_keys[i] : 0;
        const std::uint64_t cmask = (i < cone_masks.size()) ? cone_masks[i] : 0;
        tasks.push_back(aura::serve::parallel_orch::TaskSpec{
            .body = [&ev, ash, closure_pins, cid, i, pure_mode, rkey, cmask,
                     caller_apply_hold]() -> aura::serve::parallel_orch::TaskResult {
                // Issue #2746 / #2760: stamp parallel-task region + cone
                // TLS so try_acquire → try_acquire_for_region (#2724) and
                // mask-AND concurrent admit (#2754/#2757) when enabled.
                struct RegionTls {
                    explicit RegionTls(std::uint64_t k, std::uint64_t m) {
                        if (k != 0)
                            Evaluator::note_parallel_task_region_key(k);
                        if (m != 0)
                            Evaluator::note_parallel_task_cone_mask(m);
                    }
                    RegionTls(const RegionTls&) = delete;
                    RegionTls& operator=(const RegionTls&) = delete;
                    RegionTls(RegionTls&&) = delete;
                    RegionTls& operator=(RegionTls&&) = delete;
                    ~RegionTls() {
                        Evaluator::clear_parallel_task_region_key();
                        Evaluator::clear_parallel_task_cone_mask();
                    }
                } region_tls(rkey, cmask);
                aura::serve::parallel_orch::TaskResult tr;
                tr.task_index = i;
                try {
                    // Issue #2163: pure path may skip eval_mu. Force lock when
                    // a mutation boundary is already held (unsafe concurrent
                    // pure apply) — pure_fallback_locked_total.
                    // Issue #2662: also force lock when batch_force_eval_mu
                    // is set (production + opt-in flag, post a pure-contract
                    // violation in the same batch — see wire-up below).
                    // Issue #3840: RegionConcurrent + production + workspace
                    // region concurrency + ScopedParallel + non-zero
                    // region_key skips eval_mu (spawn #3728 discipline).
                    // Issue #4423: SingleWriter stays on the mutex.
                    // Soft / Serialized / BestEffortPure / zero-key
                    // stay locked.
                    // Issue #4383: production :pure #f also takes the spawn
                    // gate (agent_apply_mu_, or the region-fast claim when
                    // region_skip). Soft / Off and :pure keep eval_mu only.
                    const bool force_lock =
                        pure_mode &&
                        (ev.mutation_boundary_held() || ev.mutation_boundary_depth() > 0 ||
                         ash->batch_force_eval_mu.load(std::memory_order_relaxed));
                    const bool region_skip = ash->region_concurrent_skip_eval_mu && rkey != 0;
                    const bool use_lock = (!pure_mode || force_lock) && !region_skip;
                    const bool use_eval_gate =
                        !pure_mode && caller_apply_hold == 0 &&
                        aura::compiler::typed_audit::production_defaults_active();
                    std::unique_lock<FiberYieldingGate> lock(ash->eval_mu, std::defer_lock);
                    if (use_lock) {
                        lock.lock();
                        if (force_lock) {
                            ash->pure_fallback_locked.fetch_add(1, std::memory_order_relaxed);
                            aura::orch::g_orch_module_stats.pure_fallback_locked_total.fetch_add(
                                1, std::memory_order_relaxed);
                        }
                    } else if (pure_mode) {
                        ash->pure_unlocked_applies.fetch_add(1, std::memory_order_relaxed);
                        aura::orch::g_orch_module_stats.pure_parallel_tasks_total.fetch_add(
                            1, std::memory_order_relaxed);
                    } else {
                        ash->region_unlocked_applies.fetch_add(1, std::memory_order_relaxed);
                    }
                    auto apply_task = [&]() {
                        // Issue #1719: refuse apply on freed closure (sibling of intend).
                        if (!agent_cid_live(ev, cid)) {
                            agent_note_closure_freed_call(ev);
                            tr.ok = false;
                            tr.error = "closure-freed";
                            ash->errors[i] = tr.error;
                        } else {
                            // Issue #2163 AC3: snapshot defuse for pure-contract probe.
                            const auto defuse_before =
                                pure_mode ? ev.defuse_version() : std::uint64_t{0};
                            // Issue #2634 AC1: extend the pure-contract probe with
                            // total_mutations() + workspace_generation() snapshots.
                            // Indirect writers (engine:metrics, side caches,
                            // persistent TypeChecker reuse #2220) may mutate
                            // without bumping defuse_version; the additional
                            // snapshots catch that class of pure-contract
                            // violation. Zero cost when !pure_mode (the
                            // ?-expressions short-circuit to literal 0 below).
                            const auto mut_before =
                                pure_mode ? ev.total_mutations() : std::uint64_t{0};
                            const auto ws_gen_before =
                                pure_mode ? ev.workspace_generation() : std::uint64_t{0};
                            auto opt = ev.apply_closure(cid, {});
                            if (!opt) {
                                tr.ok = false;
                                tr.error = "apply-failed";
                                ash->errors[i] = tr.error;
                            } else if (pure_mode && !force_lock &&
                                       (ev.defuse_version() != defuse_before ||
                                        ev.total_mutations() != mut_before ||
                                        ev.workspace_generation() != ws_gen_before ||
                                        ev.mutation_boundary_held() ||
                                        ev.mutation_boundary_depth() > 0)) {
                                // Mutating thunk under :pure #t — fail task (policy).
                                tr.ok = false;
                                tr.error = "pure-contract-violated";
                                ash->errors[i] = tr.error;
                                ash->pure_contract_violated.fetch_add(1, std::memory_order_relaxed);
                                aura::orch::g_orch_module_stats.pure_contract_violated_total
                                    .fetch_add(1, std::memory_order_relaxed);
                                // Issue #2662 / #2838: production hardening —
                                // when the per-batch effective force-lock
                                // policy is on (production default under
                                // #2838, host flag, or env force-on), force
                                // remaining pure tasks in this batch to take
                                // eval_mu (best-effort-pure → serialized for
                                // the rest of the batch). NOT a transactional
                                // isolation promise — best-effort hardening.
                                // Soft / sandbox=off stays off unless host
                                // set the atomic or env force-on.
                                if (ash->force_lock_on_violation_policy) {
                                    ash->batch_force_eval_mu.store(true, std::memory_order_relaxed);
                                }
                            } else {
                                ash->values[i] = *opt;
                                if (types::is_error(*opt)) {
                                    tr.ok = false;
                                    tr.error = "task-error";
                                    ash->errors[i] = tr.error;
                                } else {
                                    tr.ok = true;
                                    tr.value = "ok";
                                }
                            }
                        }
                    };
                    if (use_eval_gate) {
                        ev.gate_spawn_apply_region(
                            rkey, /*region_fast=*/region_skip, apply_task,
                            [](std::uint64_t wait_us) {
                                aura::orch::g_orch_module_stats.agent_apply_lock_acquisitions_total
                                    .fetch_add(1, std::memory_order_relaxed);
                                aura::orch::g_orch_module_stats.agent_apply_lock_wait_us_total
                                    .fetch_add(wait_us, std::memory_order_relaxed);
                            },
                            agent_apply_gate_retry, aura::orch::orch_current_fiber_id());
                    } else {
                        apply_task();
                    }
                } catch (const std::exception& ex) {
                    tr.ok = false;
                    tr.error = ex.what();
                    ash->errors[i] = tr.error;
                } catch (...) {
                    // [SILENCE-PRIM-#615] task result records
                    // ok=false + error string for join/status
                    // (#1669 class A intentional-return-value).
                    tr.ok = false;
                    tr.error = "unknown-exception";
                    ash->errors[i] = tr.error;
                }
                return tr;
            },
            .name = "aura-task-" + std::to_string(i),
            .region_key = rkey,
            .cone_mask = cmask,
        });
    }
    st.tasks = std::move(tasks);
}
// Issue #5033: parallel-intend isolation admit + scheduler join phase.
std::optional<EvalValue> RegSplitParts::parallel_intend_join(Evaluator& ev,
                                                             ParallelIntendState& st) {
    auto& policy = st.policy;
    auto& tasks = st.tasks;
    auto& pure_mode = st.pure_mode;
    auto& ash = st.ash;
    auto build_hash = [&ev](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
        return RegSplitParts::parallel_intend_build_hash(ev, kv);
    };
    // Issue #2543: self-throttle max_concurrency from aot-hot-update-health
    // when health_bp < budget (storm / force-jit → split-batch cap=1, etc.).
    // Advisory only — never hard-fails the batch.
    {
        const auto req = std::max<std::uint32_t>(policy.max_concurrency, 1);
        const auto capped = aura::compiler::apply_hot_update_health_concurrency_cap(req);
        policy.max_concurrency = capped;
        if (capped < req) {
            aura::orch::g_orch_module_stats.orch_hot_update_health_throttle_total.fetch_add(
                1, std::memory_order_relaxed);
        }
    }
    // Issue #2400 / #2886 / #2923 / #3243: isolation SSOT before admit
    // so production missing-keys can observe / optionally deny without
    // a second ternary. Soft: production_defaults_active() is false.
    st.iso_decision = aura::serve::parallel_orch::decide_isolation(policy, tasks, pure_mode);
    const auto& iso_decision = st.iso_decision;
    const bool prod = aura::compiler::typed_audit::production_defaults_active();
    st.region_key_missing = aura::serve::parallel_orch::region_key_missing_serialized(
        iso_decision, pure_mode, tasks.size(), prod);
    const bool& region_key_missing = st.region_key_missing;
    if (region_key_missing) {
        aura::serve::parallel_orch::g_parallel_orch_stats.region_key_missing_serialized_total
            .fetch_add(1, std::memory_order_relaxed);
        // Issue #3353: production_defaults + !pure missing-keys → deny
        // (eval_mu mutate-capable; reuse #3243 hash). Soft / :pure stay
        // Serialized. env=0 soak escape. env=1 still via
        // parallel_require_region_keys_env inside deny.
        if (aura::serve::parallel_orch::parallel_require_region_keys_deny(prod,
                                                                          /*mutate_batch=*/true)) {
            aura::serve::parallel_orch::g_parallel_orch_stats.invalid_batches.fetch_add(
                1, std::memory_order_relaxed);
            auto iso_sidx = ev.push_string_heap("serialized");
            auto reason_sidx = ev.push_string_heap(
                aura::serve::parallel_orch::kSerializedReasonMissingOrOverlapKeys);
            auto st_sidx = ev.push_string_heap("invalid");
            auto rvidx = ev.vector_heap_.size();
            ev.vector_heap_.push_back({});
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"status", make_string(st_sidx)},
                {"ok-count", make_int(0)},
                {"err-count", make_int(0)},
                {"aborted-count", make_int(0)},
                {"wait-us", make_int(0)},
                {"results", make_vector(rvidx)},
                {"eval-serialized", make_bool(true)},
                {"pure", make_bool(false)},
                {"isolation-level", make_string(iso_sidx)},
                {"isolation-level-wired", make_int(1)},
                {"region-concurrent-eligible", make_bool(false)},
                {"distinct-region-keys",
                 make_int(static_cast<std::int64_t>(iso_decision.distinct_nonzero_region_keys))},
                {"region-key-missing-serialized", make_int(1)},
                {"serialized-reason", make_string(reason_sidx)},
                {"schema", make_int(kLiteralWA)},
                {"schema-3243",
                 make_int(aura::serve::parallel_orch::kParallelRegionKeyMissingIssue)},
                {"schema-aura-serve-parallel-orch-k-parallel-region-key-missing",
                 make_int(aura::serve::parallel_orch::kParallelRegionKeyMissingIssue)},
                {"issue-3243",
                 make_int(aura::serve::parallel_orch::kParallelRegionKeyMissingIssue)},
                {"signature-aura-serve-parallel-orch-k-parallel-region-key-missing",
                 make_int(aura::serve::parallel_orch::kParallelRegionKeyMissingIssue)},
            };
            return build_hash(kv);
        }
    }
    // Issue #3840: after decide_isolation, unlock eval_mu for RegionConcurrent
    // tasks under production + workspace region concurrency + ScopedParallel
    // (non-zero key checked per-task). Issue #4423: SingleWriter keeps mu.
    // Soft / Off / Serialized / BestEffortPure keep mu. decide_isolation
    // is unchanged — isolation-level may still say region-concurrent.
    ash->region_concurrent_skip_eval_mu =
        iso_decision.level == aura::serve::parallel_orch::IsolationLevel::RegionConcurrent &&
        prod && ev.workspace_region_concurrency_enabled() && ev.scoped_parallel_enabled();
    // Issue #4424: submit to the scheduler that already owns the caller
    // fiber. A stack Scheduler::run replaces g_scheduler and then stores
    // nullptr, so the outer serve loop loses the pointer while its
    // workers still load it (non-yielding join, GC misses nested heaps).
    // A local scheduler is only for the no-scheduler case; its run
    // installs the pointer and restores null on exit.
    aura::serve::Scheduler* live = nullptr;
    if (auto* cur = aura::serve::g_current_fiber)
        live = cur->owner_sched();
    if (live == nullptr)
        live = aura::serve::g_scheduler;
    auto& batch = st.batch;
    // Issue #4904: a host-thread caller (CLI main, no scheduler fiber)
    // blocks in Fiber::join below. When the call came from an IR define
    // body (force-soa: (define (go) (parallel-intend ...)) then (go)),
    // this thread holds that define's exec_mtx, and every task thunk the
    // body minted dispatches back into the same interpreter and needs
    // that mutex on a worker thread: the join never returned. Drop the
    // eval / exec mutexes across the join exactly like fiber:join and a
    // mailbox wait do (#4711 / #4717); they come back before the results
    // are read. A scheduler-fiber caller keeps its existing behaviour.
    // #5274/#5739: a host-thread body that blocks in the batch join is a
    // plain walker with live frames. Without this certified park a collector
    // snapshots its segment and waits a full STW budget for a safepoint the
    // sleeping thread can never reach, so the worker's GC slices livelock.
    // Declared before the lock guard so the unpark's sweep wait happens after
    // the eval/exec mutexes are released.
    // #5739: the batch owns task closures and results in C++ structures
    // outside the tree-walker root sets. A sibling's (gc-heap) sweep can
    // therefore free a captured env still in use (repro: 4 tasks x
    // (gc-heap) with (list k acc) returned (1 ...) for every task). Defer
    // destructive GC for the batch's lifetime; the closure-id pins stay
    // for the sweep that runs after the join.
    struct ParallelBatchGcDefer {
        ParallelBatchGcDefer() noexcept {
            aura::gc_hooks::arm_defer(aura::gc_hooks::GcDeferReason::ParallelBatch);
        }
        ~ParallelBatchGcDefer() {
            aura::gc_hooks::release_defer(aura::gc_hooks::GcDeferReason::ParallelBatch);
        }
        ParallelBatchGcDefer(const ParallelBatchGcDefer&) = delete;
        ParallelBatchGcDefer& operator=(const ParallelBatchGcDefer&) = delete;
    } batch_gc_defer;
    aura::compiler::TwPlainPark host_join_park;
    std::optional<aura::messaging::EvalMutexWaitLockGuard> host_join_wait;
    if (aura::serve::g_current_fiber == nullptr)
        host_join_wait.emplace();
    if (live != nullptr) {
        batch = aura::serve::parallel_orch::parallel_intend(*live, tasks, policy);
    } else {
        const int workers = static_cast<int>(
            std::min<std::uint32_t>(std::max<std::uint32_t>(policy.max_concurrency, 1), 8));
        aura::serve::Scheduler sched(workers);
        std::thread runner([&sched] { sched.run(); });
        batch = aura::serve::parallel_orch::parallel_intend(sched, tasks, policy);
        sched.stop();
        if (runner.joinable())
            runner.join();
    }
    host_join_wait.reset();
    return std::nullopt;
}
// Issue #5033: parallel-intend result hash projection phase.
EvalValue RegSplitParts::parallel_intend_result(Evaluator& ev, ParallelIntendState& st) {
    auto& batch = st.batch;
    auto& ash = st.ash;
    auto& pure_mode = st.pure_mode;
    const auto& iso_decision = st.iso_decision;
    const bool& region_key_missing = st.region_key_missing;
    auto build_hash = [&ev](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
        return RegSplitParts::parallel_intend_build_hash(ev, kv);
    };
    using aura::serve::parallel_orch::BatchStatus;
    const char* status_str = "invalid";
    switch (batch.status) {
        case BatchStatus::Ok:
            status_str = "ok";
            break;
        case BatchStatus::Partial:
            status_str = "partial";
            break;
        case BatchStatus::Timeout:
            status_str = "timeout";
            break;
        case BatchStatus::FailFast:
            status_str = "fail-fast";
            break;
        case BatchStatus::Invalid:
            status_str = "invalid";
            break;
        case BatchStatus::QuotaExceeded: // #1600
            status_str = "quota-exceeded";
            break;
    }
    std::vector<EvalValue> result_elems;
    result_elems.reserve(batch.results.size());
    for (std::size_t i = 0; i < batch.results.size(); ++i) {
        const auto& tr = batch.results[i];
        std::vector<std::pair<std::string, EvalValue>> tkv;
        tkv.push_back({"ok", make_bool(tr.ok)});
        tkv.push_back({"index", make_int(static_cast<std::int64_t>(i))});
        if (tr.ok) {
            EvalValue val = (i < ash->values.size()) ? ash->values[i] : make_void();
            // Issue #2632: closure values crossing the worker→main fiber
            // boundary in a parallel-intend batch must be handoff_ref'd.
            // Build a StableNodeRef from the closure's body_id and pipe
            // through handoff_ref; on unrefreshable the dedicated
            // stable_ref_handoff_reject_total counter bumps (distinct
            // from query-time export-stale-reject — see AC2 / linter).
            // 2632 AC4: parallel-intend result packaging wire-up.
            if (types::is_closure(val) && ev.workspace_flat_) {
                const auto cid = types::as_closure_id(val);
                if (cid < ev.closures_size()) {
                    // Issue #3867: sharded lookup on the owning shard —
                    // find() (no default-insert); a miss skips exactly like
                    // the old default-constructed body_id == NULL path.
                    auto& cl_sh = ev.closures_shards_[ev.closures_shard_index(cid)];
                    const auto cit = cl_sh.map.find(cid);
                    if (cit != cl_sh.map.end() && cit->second.body_id != aura::ast::NULL_NODE) {
                        const auto& cl = cit->second;
                        // Issue #2759: layout + Evaluator stamp (sole production
                        // authority) — do not write tenant/fiber by hand or rely
                        // on process-global capture under multi-tenant hard-close.
                        auto ref = ev.workspace_flat_->make_ref_layout(cl.body_id);
                        ev.stamp_stable_ref(ref);
                        (void)ev.handoff_ref(std::move(ref));
                    }
                }
            }
            tkv.push_back({"value", val});
        } else {
            std::string err =
                tr.error.empty() && i < ash->errors.size() ? ash->errors[i] : tr.error;
            if (err.empty())
                err = "error";
            auto eidx = ev.push_string_heap(err);
            tkv.push_back({"error", make_string(eidx)});
        }
        result_elems.push_back(build_hash(tkv));
    }
    auto rvidx = ev.vector_heap_.size();
    ev.vector_heap_.emplace_back(result_elems.begin(), result_elems.end());
    auto sidx = ev.push_string_heap(status_str);
    // Issue #2163: eval-serialized=#f when pure path engaged for this batch
    // and at least one task applied unlocked (not all forced-lock fallback).
    // Issue #3840: also #f when RegionConcurrent skipped eval_mu for ≥1
    // non-zero region_key task (production + workspace region concurrency).
    const auto pure_unlocked = ash->pure_unlocked_applies.load(std::memory_order_relaxed);
    const auto pure_fallback = ash->pure_fallback_locked.load(std::memory_order_relaxed);
    const auto pure_viol = ash->pure_contract_violated.load(std::memory_order_relaxed);
    const auto region_unlocked = ash->region_unlocked_applies.load(std::memory_order_relaxed);
    const bool pure_engaged = pure_mode && pure_unlocked > 0;
    const bool region_unlocked_engaged = region_unlocked > 0;
    if (pure_mode) {
        aura::orch::g_orch_module_stats.pure_parallel_batches_total.fetch_add(
            1, std::memory_order_relaxed);
    }
    // Issue #2400 / #2886 / #2923: isolation-level for Agent control planes.
    // Sole authority: aura::serve::parallel_orch::decide_isolation (pure).
    // Decision computed before admit (#3243 missing-keys observe/deny).
    // Do NOT re-derive the pure_mode / region-key ternary here.
    // Do NOT advertise pure as transactional isolation (AC4 #2400 / #2230).
    //   Serialized       — default :pure #f, zero/overlap/single keys
    //   BestEffortPure   — pure_mode (never "transactional"; #2230)
    //   RegionConcurrent — ≥2 distinct non-zero region_keys, !pure
    // C++ TaskSpec-only IsolationLevel::None is not advertised here.
    const bool region_concurrent_eligible = iso_decision.region_concurrent_eligible;
    const char* isolation_level =
        aura::serve::parallel_orch::isolation_level_cstr(iso_decision.level);
    const auto iso_sidx = ev.push_string_heap(isolation_level);
    const auto reason_sidx = ev.push_string_heap(
        region_key_missing ? aura::serve::parallel_orch::kSerializedReasonMissingOrOverlapKeys
                           : "");
    // Issue #2743: surface underlying Fiber join status (incl. reclaimed)
    // on the batch hash so residual-reclaimed is not collapsed into timeout.
    const char* join_st = "ok";
    switch (batch.join_status) {
        case aura::serve::JoinStatus::Ok:
            join_st = "ok";
            break;
        case aura::serve::JoinStatus::Timeout:
            join_st = "timeout";
            break;
        case aura::serve::JoinStatus::Cancelled:
            join_st = "cancelled";
            break;
        case aura::serve::JoinStatus::Invalid:
            join_st = "invalid";
            break;
        case aura::serve::JoinStatus::Reclaimed:
            join_st = "reclaimed";
            break;
    }
    const auto join_sidx = ev.push_string_heap(join_st);
    std::vector<std::pair<std::string, EvalValue>> kv = {
        {"status", make_string(sidx)},
        {"ok-count", make_int(static_cast<std::int64_t>(batch.ok_count))},
        {"err-count", make_int(static_cast<std::int64_t>(batch.err_count))},
        {"aborted-count", make_int(static_cast<std::int64_t>(batch.aborted_count))},
        {"wait-us", make_int(static_cast<std::int64_t>(batch.wait_us))},
        // Issue #2007 FailurePolicy outcomes
        {"retries-performed", make_int(static_cast<std::int64_t>(batch.retries_performed))},
        {"circuit-opened", make_bool(batch.circuit_opened)},
        {"results", make_vector(rvidx)},
        // Issue #2081 / #2163 / #3840: eval-serialization contract surface.
        // Default: apply_closure serialized via shared eval_mu.
        // :pure #t unlocked OR RegionConcurrent region-unlocked → #f.
        {"eval-serialized", make_bool(!(pure_engaged || region_unlocked_engaged))},
        {"pure", make_bool(pure_mode)},
        {"pure-unlocked-tasks", make_int(static_cast<std::int64_t>(pure_unlocked))},
        {"pure-fallback-locked", make_int(static_cast<std::int64_t>(pure_fallback))},
        {"pure-contract-violations", make_int(static_cast<std::int64_t>(pure_viol))},
        // Issue #2886: per-batch force-lock-applied flag (mirror #2838).
        // True iff production force-lock engaged for this batch when a
        // pure-contract violation was observed; subsequent tasks in
        // the same batch run under the force-lock. AC2 (`:pure #t` +
        // mutate) preserved: the #2886 surface is additive — the
        // existing #2838 force-lock path is unchanged.
        {"force-lock-applied", make_bool(ash->force_lock_on_violation_policy)},
        // Issue #2400: explicit isolation-level enum (additive).
        {"isolation-level", make_string(iso_sidx)},
        {"isolation-level-wired", make_int(1)},
        // Issue #2743: Fiber join status (reclaimed residual visible).
        {"join-status", make_string(join_sidx)},
        {"join-status-reclaimed",
         make_bool(batch.join_status == aura::serve::JoinStatus::Reclaimed)},
        // Issue #2746: region concurrent surface (#2724 integration).
        {"region-keys-supplied",
         make_int(static_cast<std::int64_t>(
             aura::serve::parallel_orch::g_parallel_orch_stats.region_keys_supplied_total.load(
                 std::memory_order_relaxed)))},
        {"region-concurrent-batches",
         make_int(static_cast<std::int64_t>(
             aura::serve::parallel_orch::g_parallel_orch_stats.region_concurrent_batches_total.load(
                 std::memory_order_relaxed)))},
        // Issue #2923: same IsolationDecision as isolation-level (no 2nd count).
        {"region-concurrent-eligible", make_bool(region_concurrent_eligible)},
        // Issue #3528: per-batch distinct keys (not the process-global
        // region-keys-supplied counter). Same IsolationDecision.
        {"distinct-region-keys",
         make_int(static_cast<std::int64_t>(iso_decision.distinct_nonzero_region_keys))},
        // Issue #3243: production missing/overlap keys stay Serialized
        // (no false concurrent) but host can see why. Soft / single /
        // pure: region-key-missing-serialized=0, serialized-reason="".
        {"region-key-missing-serialized", make_int(region_key_missing ? 1 : 0)},
        {"serialized-reason", make_string(reason_sidx)},
        {"schema-3243", make_int(aura::serve::parallel_orch::kParallelRegionKeyMissingIssue)},
        {"schema-aura-serve-parallel-orch-k-parallel-region-key-missing",
         make_int(aura::serve::parallel_orch::kParallelRegionKeyMissingIssue)},
        {"issue-3243", make_int(aura::serve::parallel_orch::kParallelRegionKeyMissingIssue)},
        {"signature-aura-serve-parallel-orch-k-parallel-region-key-missing",
         make_int(aura::serve::parallel_orch::kParallelRegionKeyMissingIssue)},
        {"schema", make_int(kLiteralWA)},
        {"schema-2007", make_int(kLiteralXA)},
        {"schema-schema-compat-d", make_int(kLiteralXA)},
        {"schema-2081", make_int(kLiteralYA)},
        {"schema-schema-compat-j", make_int(kLiteralYA)},
        {"schema-2163", make_int(kLiteralZA)},
        {"schema-schema-compat-o", make_int(kLiteralZA)},
        {"schema-2400", make_int(kLiteralAB)},
        {"schema-schema-compat-u", make_int(kLiteralAB)},
        {"schema-2743", make_int(kLiteralBB)},
        {"schema-schema-compat-z", make_int(kLiteralBB)},
        {"schema-2746", make_int(kLiteralCB)},
        {"schema-schema-compat-aa", make_int(kLiteralCB)},
        // Issue #2886: region-concurrent surface promoted as recommended
        // multi-agent mutate path. `region-concurrent` is a 3rd
        // isolation-level value (alongside "serialized" /
        // "best-effort-pure"); #2838 force-lock preserved under pure.
        // Existing #2746 region-keys-supplied +
        // region-concurrent-batches + region-concurrent-eligible keys
        // remain additive. Soft / Off regression green per AC5.
        {"schema-2886", make_int(kLiteralDB)},
        {"schema-best-effort-pure-compat", make_int(kLiteralDB)},
        {"issue-2886", make_int(kLiteralDB)},
        {"signature-best-effort-pure-compat", make_int(kLiteralDB)},
        {"parallel-intend-region-concurrent-wired", make_int(1)},
        // Issue #3840: RegionConcurrent apply unlocks eval_mu under
        // production + workspace region concurrency (spawn #3728 twin).
        {"schema-3840", make_int(kLiteralEB)},
        {"schema-parallel-intend-region-concurrent-wired-compat", make_int(kLiteralEB)},
        {"issue-3840", make_int(kLiteralEB)},
        {"signature-parallel-intend-region-concurrent-wired-compat", make_int(kLiteralEB)},
    };
    if (pure_engaged) {
        kv.push_back({"schema-pure-parallel", make_int(kLiteralZA)});
    }
    return build_hash(kv);
}
// Issue #5033: (orch:spawn-agent ...) identity-plane fence (#4017: raw registrar).
template <typename AddFn, typename AddRawFn>
void RegSplitParts::register_orch_spawn_agent_primitive(Evaluator& ev, AddFn& add,
                                                        AddRawFn& add_raw) {
    auto build_orch_hash =
        [&ev](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
        return RegSplitParts::build_orch_hash(ev, kv);
    };
    auto orch_keyword_key = [&ev](const EvalValue& v) -> std::string {
        return RegSplitParts::orch_keyword_key(ev, v);
    };
    auto add_deny_class = [&ev](std::vector<std::pair<std::string, EvalValue>>& kv,
                                aura::orch::AgentDenyClass cls, std::string_view detail,
                                std::uint64_t retry_ms, bool emit_retry) {
        RegSplitParts::add_deny_class(ev, kv, cls, detail, retry_ms, emit_retry);
    };
    auto add_reclaimed_pending_lifecycle = [&ev](std::vector<std::pair<std::string, EvalValue>>& kv,
                                                 bool pending) {
        RegSplitParts::add_reclaimed_pending_lifecycle(ev, kv, pending);
    };
    // ── Issue #1588 / #2011: unified src/orch/ Aura surface ────────
    //
    // (orch:spawn-agent name [thunk]
    //    [:attach-mailbox bool] [:high-water n] [:keepalive-interval-ms n])
    //   → hash {ok, id, name, schema=1588, [quota-exceeded, error]}
    // (orch:agent-join name [:timeout-ms n]) → hash {status, wait-us, ok}
    // (orch:agent-send name payload) → hash {ok, status, schema}
    // (orch:agent-recv name [:wait bool] [:timeout-ms n]) → hash {ok, empty, payload}
    // (orch:parallel-intend …) → alias of (parallel-intend …)
    // (engine:metrics "query:orch-module-stats") → OrchModuleStats snapshot
    // Issue #1966 / #2078: name→AgentHandle bookkeeping for MVP orch:spawn-agent /
    // orch:agent-join. Formerly aura::orch::AgentRegistry (public deferred
    // multi-agent surface); demoted to TU-local static table for MVP, but
    // `static` still crossed Evaluator lifetime (#1966). Issue #2078 moves
    // storage to Evaluator::agent_names_ (per-Evaluator, see
    // src/compiler/agent_name_table.h) so two CompilerService instances can
    // use the same agent name without cross-talk. Drained at ~Evaluator
    // via Evaluator::cleanup_orch_agents(). Not a multi-agent coordination
    // API — orch_mvp_scope.py --strict still guards the public surface.
    // Issue #4017: orch:spawn-agent registers through add_raw (NOT the
    // kCapStrategy-gated add above). Under Restricted the strategy gate
    // refuses the primitive with a primitive-error RefError BEFORE the
    // tenant principal fence can run — the P0 spoof deny (structured
    // ok=#f hash) was unreachable on the language surface, and RefError
    // short-circuits as Call args so AC5's hash-ref reads never executed
    // (void-miss signature on both deny and allow rows; the #4017 ship's
    // build-test was cancelled, so the rows never validated). Hosts
    // calling spawn_agent_with_mailbox directly (AC4) are already ungated
    // by kCapStrategy, so the wrapper adds no security layer here — the
    // tenant fence, quota, BP-admit, and production gates govern.
    add_raw(
        "orch:spawn-agent",
        [&ev, build_orch_hash, orch_keyword_key, add_deny_class,
         add_reclaimed_pending_lifecycle](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty() || !types::is_string(a[0])) {
                return make_primitive_error(
                    ev.string_heap_, ev.error_values_,
                    "orch:spawn-agent: usage (orch:spawn-agent name [thunk] [:kw val]…)",
                    ev.primitive_error_counter_ptr());
            }
            auto name = heap_str_from(ev.string_heap_, a[0]);
            std::optional<std::uint64_t> cid;
            std::size_t i = 1;
            if (i < a.size() && types::is_closure(a[i])) {
                cid = types::as_closure_id(a[i]);
                ++i;
            }
            // Issue #2011: optional policy keywords.
            bool attach_mailbox = true;
            std::size_t high_water = kTwoHundredFiftySix;
            std::uint32_t keepalive_interval_ms = 0;
            std::uint32_t max_no_yield_ms = 0; // Issue #2540
            // Issue #2591: per-spec BP admit threshold override
            // (multi-tenant / multi-scope isolation). nullopt → process
            // default (#2535 default=32, env override via
            // AURA_ORCH_BP_ADMIT_THRESHOLD); 0 → admit off for THIS
            // spawn (always reject under attach_mailbox); N > 0 →
            // local threshold. Gauge stays process-global; v1 isolates
            // policy per spawn, not per gauge.
            std::optional<std::uint64_t> bp_admit_threshold{};
            // Issue #2633: scope-local BP gauge key. empty = process
            // bucket (legacy / backward-compat with #2591); non-empty =
            // per-scope recent counter + admit (storm in A no longer
            // poisons B/C). Wired to AgentSpec::bp_scope_id at line 2883.
            std::string bp_scope_id{};
            // Issue #2925: consecutive BP budget before producer self-throttle.
            std::uint32_t producer_bp_budget = 0;
            // Issue #2972: per-mailbox inflight credit (0 = high_water).
            std::uint32_t mailbox_credit = 0;
            // Issue #3434: explicit tenant for this spawn. 0 = inherit
            // Evaluator capability tenant (fallback below), then parent
            // fiber assigned_tenant_id / quota TLS inside spawn_agent_with_mailbox.
            std::uint64_t tenant_id = 0;
            // Issue #3728: optional :region-key. 0 / omit → Serialized
            // (agent_apply_mu_). Non-zero under production region
            // concurrency skips the mutex (disjoint apply).
            std::uint64_t region_key = 0;
            for (; i + 1 < a.size(); i += 2) {
                auto k = orch_keyword_key(a[i]);
                auto& val = a[i + 1];
                if ((k == "attach-mailbox" || k == "attach_mailbox") && types::is_bool(val)) {
                    attach_mailbox = types::as_bool(val);
                } else if ((k == "high-water" || k == "high_water" || k == "mailbox-high-water") &&
                           types::is_int(val)) {
                    high_water =
                        static_cast<std::size_t>(std::max<std::int64_t>(1, types::as_int(val)));
                } else if ((k == "keepalive-interval-ms" || k == "keepalive_interval_ms") &&
                           types::is_int(val)) {
                    keepalive_interval_ms =
                        static_cast<std::uint32_t>(std::max<std::int64_t>(0, types::as_int(val)));
                } else if ((k == "max-no-yield-ms" || k == "max_no_yield_ms") &&
                           types::is_int(val)) {
                    // Issue #2540: cooperative yield budget (0 = off).
                    max_no_yield_ms =
                        static_cast<std::uint32_t>(std::max<std::int64_t>(0, types::as_int(val)));
                } else if ((k == "bp-admit-threshold" || k == "bp_admit_threshold") &&
                           types::is_int(val)) {
                    // Issue #2591: per-spec BP admit override. Negative
                    // or absent → leave nullopt (process default); 0 →
                    // admit off for this spawn; N > 0 → local threshold.
                    const auto raw = types::as_int(val);
                    if (raw >= 0) {
                        bp_admit_threshold = static_cast<std::uint64_t>(raw);
                    }
                } else if ((k == "bp-scope-id" || k == "bp_scope_id") && types::is_string(val)) {
                    // Issue #2633: scope-local BP gauge key. Routing
                    // string is interned via the per-Evaluator string
                    // heap so the lookup at admit preflight is O(1)
                    // (avoids re-interning on every spawn). empty
                    // string keeps the process-bucket default.
                    const auto sid = types::as_string_idx(val);
                    if (sid < ev.string_heap_.size())
                        bp_scope_id = ev.string_at(sid);
                } else if ((k == "producer-bp-budget" || k == "producer_bp_budget") &&
                           types::is_int(val)) {
                    // Issue #2925: consecutive BP self-throttle (0 = off).
                    producer_bp_budget =
                        static_cast<std::uint32_t>(std::max<std::int64_t>(0, types::as_int(val)));
                } else if ((k == "mailbox-credit" || k == "mailbox_credit") && types::is_int(val)) {
                    // Issue #2972: inflight credit (0 = use high_water).
                    mailbox_credit =
                        static_cast<std::uint32_t>(std::max<std::int64_t>(0, types::as_int(val)));
                } else if ((k == "tenant-id" || k == "tenant_id") && types::is_int(val)) {
                    // Issue #3434: explicit tenant for this spawn. 0 →
                    // Evaluator capability tenant fallback below.
                    tenant_id =
                        static_cast<std::uint64_t>(std::max<std::int64_t>(0, types::as_int(val)));
                } else if ((k == "region-key" || k == "region_key") && types::is_int(val)) {
                    // Issue #3728: disjoint-region apply skip of agent_apply_mu_.
                    region_key =
                        static_cast<std::uint64_t>(std::max<std::int64_t>(0, types::as_int(val)));
                }
            }
            SpawnAgentArgs st;
            st.name = std::move(name);
            st.cid = cid;
            st.attach_mailbox = attach_mailbox;
            st.high_water = high_water;
            st.keepalive_interval_ms = keepalive_interval_ms;
            st.max_no_yield_ms = max_no_yield_ms;
            st.bp_admit_threshold = bp_admit_threshold;
            st.bp_scope_id = std::move(bp_scope_id);
            st.producer_bp_budget = producer_bp_budget;
            st.mailbox_credit = mailbox_credit;
            st.tenant_id = tenant_id;
            st.region_key = region_key;
            if (auto err = RegSplitParts::spawn_agent_guards(ev, a, st, build_orch_hash,
                                                             orch_keyword_key, add_deny_class,
                                                             add_reclaimed_pending_lifecycle)) {
                return *err;
            }
            return RegSplitParts::spawn_agent_body(ev, a, st, build_orch_hash, add_deny_class,
                                                   add_reclaimed_pending_lifecycle);
        });
}
// Issue #5033: orch:spawn-agent identity-plane / quota guard phase.
template <typename BuildOrchHash, typename OrchKeywordKey, typename AddDenyClass,
          typename AddReclaimed>
std::optional<EvalValue>
RegSplitParts::spawn_agent_guards(Evaluator& ev, std::span<const EvalValue> a, SpawnAgentArgs& st,
                                  BuildOrchHash& build_orch_hash, OrchKeywordKey& orch_keyword_key,
                                  AddDenyClass& add_deny_class,
                                  AddReclaimed& add_reclaimed_pending_lifecycle) {
    auto& name = st.name;
    auto& prev_mailbox = st.prev_mailbox;
    auto& region_key = st.region_key;
    auto& tenant_id = st.tenant_id;
    // Issue #3467: fail closed BEFORE spawn — a name-table slot
    // that still owes Reclaimed cleanup (must_wait_reclaimed /
    // reclaimed_deferred_cleanup, production auto-wait Timeout
    // posture #3012/#3220) must not be replaced. Allowing the
    // spawn would move-assign over the pending slot in
    // AgentNameTable::put, running finish_reclaimed_cleanup_on_dtor
    // and releasing the old arena reservation while the body may
    // still be live (reclaimed_dtor_under_account_total, #3297).
    // Typed deny: no spawn (no quota consumed, no orphan body),
    // no put, old mailbox / body-stack untouched (#2661). Same
    // shape as the quota-reject hash + existing #3220 lifecycle
    // and #3251 deny-class keys (no new query key, AC1).
    // Issue #4785: capture the same-name slot's mailbox BEFORE find()
    // (find retires a Done-path-cleaned slot, and put replaces a
    // done one). Its queued backlog is handed to the replacement
    // below instead of dying with the old mailbox.
    if (!name.empty() && ev.agent_names_)
        prev_mailbox = ev.agent_names_->mailbox_of(name);
    if (!name.empty()) {
        const auto* pending = ev.agent_names_->find(name);
        // Issue #4867: a second spawn while the first body is still
        // running must not register a second agent under the same
        // name (the first would be unreachable after the join and
        // its body would leak). The #4393 live-name deny below is
        // the single rejection point: it returns the typed deny
        // hash (ok=#f / id=0 / deny-detail=name-reuse-while-live)
        // that callers already branch on.
        if (pending && (pending->must_wait_reclaimed || pending->reclaimed_deferred_cleanup)) {
            aura::orch::g_orch_module_stats.host_forget_reclaimed_risk_total.fetch_add(
                1, std::memory_order_relaxed);
            auto ridx = ev.push_string_heap(name);
            auto eidx = ev.push_string_heap(
                "orch:spawn-agent: name still reclaimed-pending — wait_reclaimed_body "
                "or abandon_reclaimed required before reuse");
            std::vector<std::pair<std::string, EvalValue>> rkv = {
                {"ok", make_bool(false)},
                {"id", make_int(0)},
                {"name", make_string(ridx)},
                {"schema", make_int(kLiteralFB)},
                {"schema-2011", make_int(kLiteralGB)},
                {"schema-schema-compat-f", make_int(kLiteralGB)},
                {"quota-exceeded", make_bool(false)},
                {"error", make_string(eidx)},
                // #3272 key shape: host still owes the SSOT
                // second-wait on this name (additive, no new key).
                {"cleanup-pending", make_bool(true)},
                {"cleanup-pending-wired", make_int(1)},
                {"schema-3272", make_int(aura::orch::kHostForgetWindowCloseIssue)},
                {"schema-aura-orch-k-host-forget-window-close",
                 make_int(aura::orch::kHostForgetWindowCloseIssue)},
                {"issue-3272", make_int(aura::orch::kHostForgetWindowCloseIssue)},
                {"signature-aura-orch-k-host-forget-window-close",
                 make_int(aura::orch::kHostForgetWindowCloseIssue)},
            };
            add_reclaimed_pending_lifecycle(rkv, /*pending=*/true);
            add_deny_class(rkv, aura::orch::AgentDenyClass::Other,
                           "name-reuse-while-reclaimed-pending", 0,
                           /*emit_retry=*/false);
            return build_orch_hash(rkv);
        }
        // Issue #4393: live name-table body (!is_done). find()
        // already retired #3805 abandon husks. Deny before
        // spawn_agent_with_mailbox: no second fiber, no
        // agents_active bump, old reservation untouched.
        // Issue #4867: the deny is face-independent. Soft used to
        // replace a live namesake on the eval path (the C++
        // AgentScope::spawn Soft append is unchanged), which left
        // the first body unreachable after the join.
        if (pending && aura::orch::slot_is_live_running(*pending)) {
            aura::orch::g_orch_module_stats.host_forget_reclaimed_risk_total.fetch_add(
                1, std::memory_order_relaxed);
            auto ridx = ev.push_string_heap(name);
            auto eidx =
                ev.push_string_heap("orch:spawn-agent: name-reuse-while-live — join or stop "
                                    "the running body before reuse");
            std::vector<std::pair<std::string, EvalValue>> rkv = {
                {"ok", make_bool(false)},
                {"id", make_int(0)},
                {"name", make_string(ridx)},
                {"schema", make_int(kLiteralFB)},
                {"schema-2011", make_int(kLiteralGB)},
                {"schema-schema-compat-f", make_int(kLiteralGB)},
                {"quota-exceeded", make_bool(false)},
                {"error", make_string(eidx)},
                {"cleanup-pending", make_bool(false)},
            };
            add_reclaimed_pending_lifecycle(rkv, /*pending=*/false);
            add_deny_class(rkv, aura::orch::AgentDenyClass::Other, "name-reuse-while-live", 0,
                           /*emit_retry=*/false);
            // Issue #4867: keep the same typed-deny surface on the
            // Soft face (add_deny_class interns only under
            // production). The duplicate rejection itself is
            // face-independent; callers branch on deny-detail.
            if (!aura::compiler::typed_audit::production_defaults_active()) {
                auto cidx = ev.push_string_heap("other");
                rkv.emplace_back("deny-class", make_string(cidx));
                auto didx = ev.push_string_heap("name-reuse-while-live");
                rkv.emplace_back("deny-detail", make_string(didx));
            }
            return build_orch_hash(rkv);
        }
    }
    // Issue #3937: reverse of #3925. Production spawn-agent of a
    // name AgentScope::find still resolves as live (ok + fiber)
    // must not put — resolve is name-table first, so send/join
    // would hit the new mailbox while directory still lists
    // Scope. Soft/Off: keep dual occupancy (#3925 AC5).
    if (aura::compiler::typed_audit::production_defaults_active() && !name.empty()) {
        if (auto* scope = aura::orch::find_agent_scope(static_cast<void*>(&ev))) {
            if (auto* live = scope->find(name); live && live->ok && live->fiber) {
                aura::orch::g_orch_module_stats.host_forget_reclaimed_risk_total.fetch_add(
                    1, std::memory_order_relaxed);
                auto ridx = ev.push_string_heap(name);
                auto eidx =
                    ev.push_string_heap("orch:spawn-agent: name live in AgentScope — join or stop "
                                        "before spawn-agent of the same name");
                std::vector<std::pair<std::string, EvalValue>> rkv = {
                    {"ok", make_bool(false)},
                    {"id", make_int(0)},
                    {"name", make_string(ridx)},
                    {"schema", make_int(kLiteralFB)},
                    {"schema-2011", make_int(kLiteralGB)},
                    {"schema-schema-compat-f", make_int(kLiteralGB)},
                    {"quota-exceeded", make_bool(false)},
                    {"error", make_string(eidx)},
                    {"cleanup-pending", make_bool(false)},
                };
                add_reclaimed_pending_lifecycle(rkv, /*pending=*/false);
                add_deny_class(rkv, aura::orch::AgentDenyClass::Other,
                               "name-reuse-while-live-scope", 0,
                               /*emit_retry=*/false);
                return build_orch_hash(rkv);
            }
        }
    }
    // Issue #4017: explicit :tenant-id must match capability_tenant_id()
    // or the caller holds TenantAdmin (#3086 shape). Soft/Off allow.
    // Deny BEFORE sched/body/spawn — zero fiber/quota side effects.
    {
        const auto caller = ev.capability_tenant_id();
        const auto requested = tenant_id;
        if (requested != 0 && !aura::orch::spawn_tenant_principal_allows(requested, caller)) {
            aura::orch::g_orch_module_stats.spawn_failures.fetch_add(1, std::memory_order_relaxed);
            aura::orch::emit_spawn_tenant_spoof_se(requested, caller);
            const auto err = aura::orch::spawn_tenant_spoof_error(requested, caller);
            auto nidx = ev.push_string_heap(name);
            auto eidx = ev.push_string_heap(err);
            std::vector<std::pair<std::string, EvalValue>> rkv = {
                {"ok", make_bool(false)},
                {"id", make_int(0)},
                {"name", make_string(nidx)},
                {"schema", make_int(kLiteralFB)},
                {"schema-2011", make_int(kLiteralGB)},
                {"schema-schema-compat-f", make_int(kLiteralGB)},
                {"quota-exceeded", make_bool(false)},
                {"error", make_string(eidx)},
            };
            add_deny_class(rkv, aura::orch::AgentDenyClass::Other, "tenant-spoof", 0,
                           /*emit_retry=*/false);
            return build_orch_hash(rkv);
        }
    }
    // Issue #4280: name-table plane shares the #4238 admit predicate.
    // Production + ≥2 live mutate slots in THIS table (spawn-agent
    // defaults mutation_boundary) with <2 distinct non-zero
    // region_keys → typed deny, no spawn, no put. Same counter and
    // missing-or-overlap-keys face as Scope. Soft / Off: one
    // production load and out. Keys are never invented. Scope
    // spawn and RestartN keep their own gates (#4238 / #4281).
    if (aura::compiler::typed_audit::production_defaults_active() && ev.agent_names_) {
        std::vector<std::uint64_t> live_keys;
        ev.agent_names_->append_live_region_keys(live_keys, name);
        std::vector<aura::serve::parallel_orch::TaskSpec> tasks(live_keys.size() + 1);
        for (std::size_t ki = 0; ki < live_keys.size(); ++ki)
            tasks[ki].region_key = live_keys[ki];
        tasks.back().region_key = region_key;
        if (tasks.size() >= 2) {
            const auto dec = aura::serve::parallel_orch::decide_isolation(
                aura::serve::parallel_orch::ParallelPolicy{}, tasks,
                /*pure_mode=*/false);
            const bool missing = aura::serve::parallel_orch::region_key_missing_serialized(
                dec, /*pure_mode=*/false, tasks.size(), /*production=*/true);
            if (missing && aura::serve::parallel_orch::parallel_require_region_keys_deny(
                               /*production=*/true, /*mutate_batch=*/true)) {
                aura::serve::parallel_orch::g_parallel_orch_stats
                    .region_key_missing_serialized_total.fetch_add(1, std::memory_order_relaxed);
                auto nidx = ev.push_string_heap(name);
                auto eidx =
                    ev.push_string_heap("orch:spawn-agent: region-key-missing spawn deny (#4280)");
                std::vector<std::pair<std::string, EvalValue>> rkv = {
                    {"ok", make_bool(false)},
                    {"id", make_int(0)},
                    {"name", make_string(nidx)},
                    {"schema", make_int(kLiteralFB)},
                    {"schema-2011", make_int(kLiteralGB)},
                    {"schema-schema-compat-f", make_int(kLiteralGB)},
                    {"quota-exceeded", make_bool(false)},
                    {"error", make_string(eidx)},
                };
                add_deny_class(rkv, aura::orch::AgentDenyClass::Other,
                               aura::serve::parallel_orch::kSerializedReasonMissingOrOverlapKeys, 0,
                               /*emit_retry=*/false);
                return build_orch_hash(rkv);
            }
        }
    }
    return std::nullopt;
}
// Issue #5033: orch:spawn-agent spec / spawn / result phase.
template <typename BuildOrchHash, typename AddDenyClass, typename AddReclaimed>
EvalValue RegSplitParts::spawn_agent_body(Evaluator& ev, std::span<const EvalValue> a,
                                          SpawnAgentArgs& st, BuildOrchHash& build_orch_hash,
                                          AddDenyClass& add_deny_class,
                                          AddReclaimed& add_reclaimed_pending_lifecycle) {
    auto& name = st.name;
    auto& cid = st.cid;
    auto& attach_mailbox = st.attach_mailbox;
    auto& high_water = st.high_water;
    auto& keepalive_interval_ms = st.keepalive_interval_ms;
    auto& max_no_yield_ms = st.max_no_yield_ms;
    auto& bp_admit_threshold = st.bp_admit_threshold;
    auto& bp_scope_id = st.bp_scope_id;
    auto& producer_bp_budget = st.producer_bp_budget;
    auto& mailbox_credit = st.mailbox_credit;
    auto& tenant_id = st.tenant_id;
    auto& region_key = st.region_key;
    auto& prev_mailbox = st.prev_mailbox;
    (void)orch_scheduler();
    // Issue #4822: body failure slot read back by orch:agent-join.
    auto body_outcome = std::make_shared<aura::orch::AgentHandle::BodyOutcome>();
    // Issue #4842: spawned from inside another agent body?
    // Issue #4853: the hold depth is a THREAD-local, but the body can
    // migrate to another worker across the join wait (the body yields
    // inside the soft orch window). On the new thread the depth reads
    // 0, so the child thought nobody held the apply gate and queued
    // for it -- while its own parent held it -> the parent's inner
    // scope-join-all timed out with err=0 ok=0 (and the 4-agent repro
    // hung). The per-FIBER soft-boundary flag follows the body across
    // the migration, so use it as well.
    // Issue #4842: and the inherited execution-context flag follows
    // the body across a fiber:spawn thread boundary (same helper).
    const bool nested_body = nested_body_context();
    auto body = [&ev, cid, region_key, body_outcome, nested_body]() {
        if (!cid)
            return;
        auto note_failure = [&body_outcome](std::string msg) {
            std::scoped_lock<std::mutex> lk(body_outcome->mu);
            body_outcome->failed = true;
            body_outcome->error = std::move(msg);
        };
        try {
            // Issue #2158: per-Evaluator apply gate — not process-static.
            // try_acquire reject path never reaches this body (agent_spawn.h
            // wraps body after aura_orch_agent_body_try_acquire_ex succeeds),
            // so we never hold agent_apply_mu_ on quota-reject (AC5).
            // Issue #3728: skip the mutex when ScopedParallel and a
            // non-zero region key are the isolation token
            // (production region concurrency). Issue #4423:
            // SingleWriter / Soft/Off / key==0 keep the lock.
            // Only the body's own error value is a body failure. The
            // runtime refusals (closure-freed / apply-failed, #4765)
            // keep their existing join contract and observe counters.
            auto fail = apply_spawn_closure_maybe_locked(ev, *cid, region_key, nested_body);
            if (fail && *fail != "closure-freed" && *fail != "apply-failed")
                note_failure(std::move(*fail));
        } catch (const std::exception& e) {
            // [SILENCE-PRIM-#615] no rethrow on the fiber; the
            // failure surfaces via orch:agent-join (#4822).
            note_failure(e.what());
        } catch (...) {
            // [SILENCE-PRIM-#615] non-std throw: recorded for
            // orch:agent-join (#4822), not rethrown on the fiber.
            note_failure("exception");
        }
    };
    aura::orch::AgentSpec spec;
    spec.name = name;
    spec.body = std::move(body);
    // Issue #4725: pin the closure until the fiber body applies it.
    spec.body_evaluator = static_cast<void*>(&ev);
    spec.body_closure_id = cid.value_or(0);
    spec.attach_mailbox = attach_mailbox;
    spec.mailbox_high_water = high_water;
    spec.keepalive_interval_ms = keepalive_interval_ms;
    spec.max_no_yield_ms = max_no_yield_ms;       // Issue #2540
    spec.bp_admit_threshold = bp_admit_threshold; // Issue #2591
    spec.bp_scope_id = std::move(bp_scope_id);    // Issue #2633
    spec.producer_bp_budget = producer_bp_budget; // Issue #2925
    spec.mailbox_credit = mailbox_credit;         // Issue #2972
    // Issue #3434: tenant mandate — explicit :tenant-id wins, else
    // inherit the Evaluator capability tenant (production spawn
    // stamps Fiber::assigned_tenant_id so the TenantScope resume
    // mandate arms; Soft/Off / legacy single-tenant stay 0).
    // Issue #4017: principal fence runs earlier (pre-sched).
    spec.tenant_id = tenant_id != 0 ? tenant_id : ev.capability_tenant_id();
    // Issue #3803 / #3728: stamp AgentSpec.region_key so AgentScope
    // join observe + fiber TLS apply see the same key (0 = Serialized).
    spec.region_key = region_key;
    // Issue #5053: the body must not run before this prim published the
    // handle in the name table — a worker that looks itself up by name
    // (orch:agent-recv "<own name>") would otherwise race the registration
    // and fail with "unknown agent". The gate is released right after the
    // put (run) or on the deny paths (cancel).
    auto publish_gate = std::make_shared<aura::orch::AgentPublishGate>();
    spec.publish_gate = publish_gate;
    auto handle = aura::orch::spawn_agent_with_mailbox(orch_scheduler(), std::move(spec));
    handle.body_outcome = body_outcome;
    // Issue #2009: move-only handle; snapshot then put on success.
    bool ok = handle.ok;
    const bool quota_exceeded = handle.quota_exceeded;
    const auto id = handle.id;
    const std::string out_name = handle.name.empty() ? name : handle.name;
    const std::string err = handle.error;
    // Issue #2079: structured quota-reject fields (snapshot before any handle move).
    const std::string qdim = handle.quota_dimension;
    const std::uint64_t qused = handle.quota_used;
    const std::uint64_t qlimit = handle.quota_limit;
    const std::uint64_t qretry = handle.retry_after_ms;
    // Issue #2079 / #2155: put ONLY on ok. Quota-reject must never
    // register into agent_names_ (no leaked name-table slots).
    // Issue #3467: put is non-consuming on deny — if the name is
    // still Reclaimed-pending, keep the handle and report !ok.
    bool put_refused = false;
    aura::orch::AgentHandle* stored = nullptr;
    if (ok) {
        // Issue #4393: nullptr means the occupant is still pending
        // or still running. The fresh handle was not stored.
        // Cancel it and transfer the agents_active one-shot.
        stored = ev.agent_names_->put(std::move(handle));
        if (stored == nullptr) {
            ok = false;
            put_refused = true;
            aura::orch::release_refused_spawn(handle);
            // Issue #5053: a refused spawn must not run its body.
            publish_gate->release(false);
        }
    } else {
        // Issue #5053: the spawn itself was refused — no body may run.
        publish_gate->release(false);
    }
    // Issue #5053: the handle is published — the body may run now.
    if (ok)
        publish_gate->release(true);
    // Issue #4785: same-name respawn used to return ok while the
    // old mailbox's queued messages vanished with it. The
    // replacement now takes the backlog over (FIFO, ahead of any
    // later send). Messages the new mailbox cannot accept (no
    // mailbox attached / backpressure / closed) are counted and
    // reported as dropped-messages — never silent.
    std::int64_t inherited_messages = 0;
    std::int64_t dropped_messages = 0;
    if (ok && stored && prev_mailbox && prev_mailbox != stored->mailbox) {
        auto backlog = prev_mailbox->take_all_for_handover();
        for (auto& m : backlog) {
            if (stored->mailbox &&
                stored->mailbox->push(std::move(m)) == aura::serve::mf_mailbox::PushStatus::Ok)
                ++inherited_messages;
            else
                ++dropped_messages;
        }
    }
    // Issue #2011 / #2079: quota reject returns a structured hash (not
    // primitive-error) so Agent frameworks can branch on quota-dimension /
    // quota-used / quota-limit / retry-after-ms without parsing error
    // strings. Field names align with `query:resource-quota-stats` and
    // `query:orch-module-stats` keys for consistency.
    if (!ok && quota_exceeded) {
        // Issue #2155: invariant — this attempt did not put. A prior
        // live agent may still occupy the same name; that is fine.
        // Handle was never moved into the table on this path; its
        // destructor releases any residual (none).
        const auto nidx = ev.push_string_heap(out_name);
        std::vector<std::pair<std::string, EvalValue>> qkv = {
            {"ok", make_bool(false)},
            {"id", make_int(0)},
            {"name", make_string(nidx)},
            {"quota-exceeded", make_bool(true)},
            {"schema", make_int(kLiteralFB)},
            {"schema-2011", make_int(kLiteralGB)},
            {"schema-schema-compat-f", make_int(kLiteralGB)},
            {"schema-2079", make_int(kLiteralHB)},
            {"schema-schema-compat-h", make_int(kLiteralHB)},
            {"schema-2155", make_int(aura::orch::kSpawnQuotaNoLeakIssue)},
            {"schema-aura-orch-k-spawn-quota-no-leak",
             make_int(aura::orch::kSpawnQuotaNoLeakIssue)},
            {"spawn-quota-reject-no-leak",
             make_int(static_cast<std::int64_t>(
                 aura::orch::g_orch_module_stats.spawn_quota_reject_no_leak.load(
                     std::memory_order_relaxed)))},
        };
        if (!qdim.empty()) {
            auto qidx = ev.push_string_heap(qdim);
            qkv.push_back({"quota-dimension", make_string(qidx)});
        }
        qkv.push_back({"quota-used", make_int(static_cast<std::int64_t>(qused))});
        qkv.push_back({"quota-limit", make_int(static_cast<std::int64_t>(qlimit))});
        qkv.push_back({"retry-after-ms", make_int(static_cast<std::int64_t>(qretry))});
        const std::string qerr =
            err.empty() ? std::string("ResourceQuotaExceeded: orch spawn rejected") : err;
        auto eidx = ev.push_string_heap(qerr);
        qkv.push_back({"error", make_string(eidx)});
        // Issue #3251 / #3777: prefer handle.deny_class (ScheduleGate /
        // Quota / BpAdmit) when stamped; else legacy qdim mapping.
        // retry-after-ms already on this hash (emit_retry=false).
        const auto dcls = (handle.deny_class != aura::orch::AgentDenyClass::None)
                              ? handle.deny_class
                              : ((qdim == "mailbox-bp") ? aura::orch::AgentDenyClass::BpAdmit
                                                        : aura::orch::AgentDenyClass::Quota);
        add_deny_class(qkv, dcls, qdim, qretry, /*emit_retry=*/false);
        return build_orch_hash(qkv);
    }
    auto nidx = ev.push_string_heap(out_name);
    std::vector<std::pair<std::string, EvalValue>> kv = {
        {"ok", make_bool(ok)},
        {"id",
         make_int(put_refused ? static_cast<std::int64_t>(0) : static_cast<std::int64_t>(id))},
        {"name", make_string(nidx)},
        {"schema", make_int(kLiteralFB)},
        {"schema-2011", make_int(kLiteralGB)},
        {"schema-schema-compat-f", make_int(kLiteralGB)},
        {"quota-exceeded", make_bool(quota_exceeded)},
        // Issue #4785: same-name respawn mailbox handover face.
        {"inherited-messages", make_int(inherited_messages)},
        {"dropped-messages", make_int(dropped_messages)},
    };
    if (put_refused) {
        auto eidx = ev.push_string_heap("orch:spawn-agent: name-reuse-while-live — join or stop "
                                        "the running body before reuse");
        kv.push_back({"error", make_string(eidx)});
        kv.push_back({"cleanup-pending", make_bool(false)});
        add_deny_class(kv, aura::orch::AgentDenyClass::Other, "name-reuse-while-live", 0,
                       /*emit_retry=*/false);
    } else if (!ok && !err.empty()) {
        auto eidx = ev.push_string_heap(err);
        kv.push_back({"error", make_string(eidx)});
    }
    return build_orch_hash(kv);
}
// Issue #5033: (orch:agent-join name ...) handle join.
template <typename AddFn>
void RegSplitParts::register_agent_join_primitive(Evaluator& ev, AddFn& add) {
    auto build_orch_hash =
        [&ev](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
        return RegSplitParts::build_orch_hash(ev, kv);
    };
    auto orch_keyword_key = [&ev](const EvalValue& v) -> std::string {
        return RegSplitParts::orch_keyword_key(ev, v);
    };
    auto add_deny_class = [&ev](std::vector<std::pair<std::string, EvalValue>>& kv,
                                aura::orch::AgentDenyClass cls, std::string_view detail,
                                std::uint64_t retry_ms, bool emit_retry) {
        RegSplitParts::add_deny_class(ev, kv, cls, detail, retry_ms, emit_retry);
    };
    auto add_identity_plane = [&ev](std::vector<std::pair<std::string, EvalValue>>& kv,
                                    const char* plane) {
        RegSplitParts::add_identity_plane(ev, kv, plane);
    };
    auto add_reclaimed_pending_lifecycle = [&ev](std::vector<std::pair<std::string, EvalValue>>& kv,
                                                 bool pending) {
        RegSplitParts::add_reclaimed_pending_lifecycle(ev, kv, pending);
    };
    // (orch:agent-join name [:timeout-ms n] [:drain-ms n])
    // Issue #2153: :drain-ms secondary cancel-drain window (default 2000).
    add("orch:agent-join",
        [&ev, build_orch_hash, orch_keyword_key, add_identity_plane, add_deny_class,
         add_reclaimed_pending_lifecycle](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty()) {
                return make_primitive_error(ev.string_heap_, ev.error_values_,
                                            "orch:agent-join: need name",
                                            ev.primitive_error_counter_ptr());
            }
            aura::orch::JoinPolicy policy{};
            policy.drain_ms = aura::orch::kDefaultJoinDrainMs;
            bool debug_report = false; // Issue #4832: :debug / :verbose
            // agent-join has a leading name argument: keyword pairs start
            // at index 1 (scope-join-all has no name and starts at 0).
            for (std::size_t i = 1; i + 1 < a.size(); i += 2) {
                auto k = orch_keyword_key(a[i]);
                if ((k == "timeout-ms" || k == "timeout_ms") && types::is_int(a[i + 1]))
                    policy.primary_ms = static_cast<std::uint64_t>(
                        std::max<std::int64_t>(0, types::as_int(a[i + 1])));
                else if ((k == "drain-ms" || k == "drain_ms") && types::is_int(a[i + 1]))
                    policy.drain_ms = static_cast<std::uint64_t>(
                        std::max<std::int64_t>(0, types::as_int(a[i + 1])));
                else if ((k == "wait-reclaimed-ms" || k == "wait_reclaimed_ms") &&
                         types::is_int(a[i + 1]))
                    policy.wait_reclaimed_ms = static_cast<std::uint64_t>(
                        std::max<std::int64_t>(0, types::as_int(a[i + 1])));
                else if ((k == "debug" || k == "verbose") && types::is_bool(a[i + 1]))
                    debug_report = types::as_bool(a[i + 1]);
            }
            // Issue #4867: reject unknown/invalid keyword arguments and
            // negative timeouts instead of silently using the default.
            for (std::size_t i = 1; i + 1 < a.size(); i += 2) {
                auto k = orch_keyword_key(a[i]);
                auto& val = a[i + 1];
                if (k == "timeout-ms" || k == "timeout_ms") {
                    if (!types::is_int(val))
                        return make_primitive_error(
                            ev.string_heap_, ev.error_values_,
                            "orch:agent-join: :timeout-ms expects an integer",
                            ev.primitive_error_counter_ptr());
                    if (types::as_int(val) < 0)
                        return make_primitive_error(
                            ev.string_heap_, ev.error_values_,
                            "orch:agent-join: :timeout-ms must not be negative",
                            ev.primitive_error_counter_ptr());
                } else if (k == "drain-ms" || k == "drain_ms") {
                    if (!types::is_int(val))
                        return make_primitive_error(ev.string_heap_, ev.error_values_,
                                                    "orch:agent-join: :drain-ms expects an integer",
                                                    ev.primitive_error_counter_ptr());
                } else if (k == "wait-reclaimed-ms" || k == "wait_reclaimed_ms") {
                    if (!types::is_int(val))
                        return make_primitive_error(
                            ev.string_heap_, ev.error_values_,
                            "orch:agent-join: :wait-reclaimed-ms expects an integer",
                            ev.primitive_error_counter_ptr());
                } else if (k == "debug" || k == "verbose") {
                    if (!types::is_bool(val))
                        return make_primitive_error(ev.string_heap_, ev.error_values_,
                                                    "orch:agent-join: :debug expects a boolean",
                                                    ev.primitive_error_counter_ptr());
                } else {
                    return make_primitive_error(ev.string_heap_, ev.error_values_,
                                                std::string("orch:agent-join: unknown keyword :") +
                                                    std::string(k),
                                                ev.primitive_error_counter_ptr());
                }
            }
            aura::orch::AgentHandle* hp = nullptr;
            // Issue #4138: non-null only when resolve_aura_agent hit the
            // Scope plane — name-table joins need no compact (#3598
            // erases clean slots on find).
            aura::orch::AgentScope* join_scope = nullptr;
            if (types::is_string(a[0])) {
                auto name = heap_str_from(ev.string_heap_, a[0]);
                // Issue #3442: name-table first, then session-local scope find.
                // Issue #4138: plane-detecting overload (see resolve comment).
                hp = resolve_aura_agent(ev, name, &join_scope);
            }
            // Join-by-id is intentionally not supported (name-keyed).
            if (!hp) {
                std::vector<std::pair<std::string, EvalValue>> kv = {
                    {"ok", make_bool(false)},
                    {"status",
                     [&] {
                         auto s = ev.push_string_heap("invalid");
                         return make_string(s);
                     }()},
                    {"wait-us", make_int(0)},
                    {"schema", make_int(kLiteralFB)},
                    {"schema-2011", make_int(kLiteralGB)},
                    {"schema-schema-compat-f", make_int(kLiteralGB)},
                    {"schema-2153", make_int(aura::orch::kJoinDrainTimeoutIssue)},
                    {"schema-aura-orch-k-join-drain-timeout",
                     make_int(aura::orch::kJoinDrainTimeoutIssue)},
                    {"drain-ms", make_int(static_cast<std::int64_t>(policy.drain_ms))},
                };
                // Issue #3216: name-table miss (production-only intern).
                add_identity_plane(kv, "name-table");
                strip_internal_join_markers(kv, debug_report); // Issue #4832
                return build_orch_hash(kv);
            }
            return RegSplitParts::agent_join_result(
                ev, a, hp, join_scope, policy, debug_report, build_orch_hash, add_deny_class,
                add_identity_plane, add_reclaimed_pending_lifecycle);
        });
}
// Issue #5033: orch:agent-join result projection (phase).
template <typename Handle, typename Scope, typename Policy, typename BuildOrchHash,
          typename AddDenyClass, typename AddIdentityPlane, typename AddReclaimed>
EvalValue RegSplitParts::agent_join_result(Evaluator& ev, std::span<const EvalValue> a, Handle* hp,
                                           Scope* join_scope, const Policy& policy,
                                           bool debug_report, BuildOrchHash& build_orch_hash,
                                           AddDenyClass& add_deny_class,
                                           AddIdentityPlane& add_identity_plane,
                                           AddReclaimed& add_reclaimed_pending_lifecycle) {
    auto jr = aura::orch::join_agent(*hp, policy);
    // #3051 language surface; Issue #3595 bounded retry; #3923
    // skip if join_agent already auto-waited (wait_reclaimed_used).
    if (!hp->wait_reclaimed_used)
        jr.wait_us += aura::orch::maybe_auto_wait_reclaimed_production(
            *hp, policy.wait_reclaimed_ms.has_value(),
            aura::orch::reclaimed_retry_budget_ms(policy.drain_ms));
    const char* st = "ok";
    switch (jr.status) {
        case aura::serve::JoinStatus::Ok:
            st = "ok";
            break;
        case aura::serve::JoinStatus::Timeout:
            st = "timeout";
            break;
        case aura::serve::JoinStatus::Cancelled:
            st = "cancelled";
            break;
        case aura::serve::JoinStatus::Invalid:
            st = "invalid";
            break;
        // Issue #2467 / #2743: target force-reclaimed but body still
        // executing. Joiner deferred cleanup (no UAF). Map to
        // "reclaimed" status string so orch hash surfaces the
        // new path for dashboards + operator queries.
        case aura::serve::JoinStatus::Reclaimed:
            st = "reclaimed";
            break;
    }
    if (jr.status == aura::serve::JoinStatus::Reclaimed) {
        // Issue #2743 AC4: Aura-side agent-join reclaimed counter
        // (join_reclaimed_deferred_cleanup_total remains authoritative
        // for C++ cleanup path).
        aura::orch::g_orch_module_stats.agent_join_reclaimed_total.fetch_add(
            1, std::memory_order_relaxed);
    }
    // Issue #4822: an Ok join of a body that failed on its own is an
    // error, not a success (twin of #4783 scope-join partial).
    std::string body_err;
    const bool body_failed = jr.status == aura::serve::JoinStatus::Ok && hp->body_failed(&body_err);
    if (body_failed)
        st = "error";
    auto sidx = ev.push_string_heap(st);
    std::vector<std::pair<std::string, EvalValue>> kv = {
        {"ok", make_bool(jr.status == aura::serve::JoinStatus::Ok && !body_failed)},
        {"status", make_string(sidx)},
        {"wait-us", make_int(static_cast<std::int64_t>(jr.wait_us))},
        {"schema", make_int(kLiteralFB)},
        {"schema-2011", make_int(kLiteralGB)},
        {"schema-schema-compat-f", make_int(kLiteralGB)},
        {"schema-2153", make_int(aura::orch::kJoinDrainTimeoutIssue)},
        {"schema-aura-orch-k-join-drain-timeout", make_int(aura::orch::kJoinDrainTimeoutIssue)},
        {"schema-2743", make_int(kLiteralBB)},
        {"schema-schema-compat-z", make_int(kLiteralBB)},
        {"issue-2743", make_int(kLiteralBB)},
        {"signature-schema-compat-i", make_int(kLiteralBB)},
        {"drain-ms", make_int(static_cast<std::int64_t>(policy.drain_ms))},
    };
    if (body_failed) {
        auto eidx = ev.push_string_heap(body_err);
        kv.emplace_back("error", make_string(eidx));
    }
    // Issue #2885: per-join still-running SLA on the Reclaimed path.
    // Additive hash keys — Ok / Timeout / Cancelled pay zero extra
    // (no new keys per AC2). #2661 contract unchanged: defer path
    // still only runs global-table drops + bumps
    // join_reclaimed_deferred_cleanup_total (no body-stack free).
    // Soft / unit / sandbox=off regression green (these keys only
    // surface when Reclaimed is observed, which only happens under
    // Restricted/Strict production hard-reclaim).
    //
    // Issue #2945: reservation-held + mailbox-held explicit flags
    // on Reclaimed only (refine #2885/#2661). Hosts branch cleanup
    // policy from the join hash without polling C++ residual state.
    // Zero-cost on Ok/Timeout/Cancelled (keys absent). Does not
    // change complete_agent_join_cleanup Reclaimed mechanics.
    if (jr.status == aura::serve::JoinStatus::Reclaimed) {
        bool still_running = false;
        std::int64_t reclaim_age_ms = 0;
        // hp is the name-table AgentHandle* looked up above.
        if (hp->fiber) {
            still_running = hp->fiber->still_running_after_reclaim_counted();
            const auto reclaimed_ns = hp->fiber->mark_reclaimed_steady_clock_ns();
            if (reclaimed_ns > 0) {
                const auto now_ns = std::chrono::steady_clock::now().time_since_epoch().count();
                if (now_ns > reclaimed_ns)
                    reclaim_age_ms = (now_ns - reclaimed_ns) / kOneMillion;
            }
        }
        // Issue #2945: explicit held flags (1 iff residual still owned).
        const bool reservation_held = (hp->reserved_memory_bytes != 0);
        const bool mailbox_held = (hp->mailbox != nullptr);
        kv.emplace_back("still-running", make_bool(still_running));
        kv.emplace_back("reclaim-age-ms", make_int(reclaim_age_ms));
        kv.emplace_back("deferred-cleanup", make_bool(true));
        kv.emplace_back("reservation-held", make_bool(reservation_held));
        kv.emplace_back("mailbox-held", make_bool(mailbox_held));
        (kv.emplace_back("schema-2885", make_int(kLiteralIB)),
         kv.emplace_back("schema-mailbox-held-compat", make_int(kLiteralIB)));
        (kv.emplace_back("issue-2885", make_int(kLiteralIB)),
         kv.emplace_back("signature-mailbox-held-compat", make_int(kLiteralIB)));
        kv.emplace_back("agent-join-still-running-wired", make_int(1));
        (kv.emplace_back("schema-2945", make_int(kLiteralJB)),
         kv.emplace_back("schema-agent-join-still-running-wired-compat", make_int(kLiteralJB)));
        (kv.emplace_back("issue-2945", make_int(kLiteralJB)),
         kv.emplace_back("signature-agent-join-still-running-wired-compat", make_int(kLiteralJB)));
        kv.emplace_back("agent-join-held-flags-wired", make_int(1));
        // Issue #2970: optional auto-wait surface — wait-reclaimed /
        // wait-timeout keys only on the Reclaimed path (parity #2885:
        // Ok / Timeout / Cancelled pay zero extra keys). hp flags are
        // set by join_agent / join_agents when wait_reclaimed_ms was
        // configured and wait_reclaimed_body ran once after Reclaimed.
        kv.emplace_back("wait-reclaimed", make_bool(hp->wait_reclaimed_used));
        kv.emplace_back("wait-timeout", make_bool(hp->wait_reclaimed_timeout));
        kv.emplace_back("wait-reclaimed-timeout", make_bool(hp->wait_reclaimed_timeout));
        (kv.emplace_back("schema-2970", make_int(kLiteralKB)),
         kv.emplace_back("schema-wait-reclaimed-timeout-compat", make_int(kLiteralKB)));
        (kv.emplace_back("issue-2970", make_int(kLiteralKB)),
         kv.emplace_back("signature-wait-reclaimed-timeout-compat", make_int(kLiteralKB)));
        kv.emplace_back("join-wait-reclaimed-wired", make_int(1));
        // Issue #3012: production Reclaimed + unset wait → hosts
        // fail-closed on must-wait-reclaimed. Soft stays 0.
        kv.emplace_back("must-wait-reclaimed", make_bool(hp->must_wait_reclaimed));
        (kv.emplace_back("schema-3012", make_int(kLiteralLB)),
         kv.emplace_back("schema-must-wait-reclaimed-compat", make_int(kLiteralLB)));
        (kv.emplace_back("issue-3012", make_int(kLiteralLB)),
         kv.emplace_back("signature-must-wait-reclaimed-compat", make_int(kLiteralLB)));
        kv.emplace_back("must-wait-reclaimed-wired", make_int(1));
        // Issue #3051: after optional auto-wait, wait-reclaimed /
        // wait-timeout / held flags above are authoritative.
        (kv.emplace_back("schema-3051", make_int(kLiteralMB)),
         kv.emplace_back("schema-must-wait-reclaimed-wired-compat", make_int(kLiteralMB)));
        (kv.emplace_back("issue-3051", make_int(kLiteralMB)),
         kv.emplace_back("signature-must-wait-reclaimed-wired-compat", make_int(kLiteralMB)));
        kv.emplace_back("join-auto-wait-reclaimed-wired", make_int(1));
        // Issue #3220: Timeout after auto-wait still holds the
        // name; additive lifecycle so Agents do not reuse it.
        add_reclaimed_pending_lifecycle(kv,
                                        hp->must_wait_reclaimed || hp->reclaimed_deferred_cleanup);
        // Issue #3272: single documented fail-closed flag — after
        // production auto-wait Timeout, cleanup is still owed on
        // this handle (must_wait_reclaimed true / deferred cleanup
        // pending). Hosts that keep the handle long-lived branch on
        // cleanup-pending and call ensure_reclaimed_cleanup (SSOT
        // second-wait, #3087/#3245) once the body exits; dtor is
        // the last resort (#3012). Soft / explicit wait / Ok
        // auto-wait: key stays #f (zero extra on Ok/Timeout/Cancelled
        // non-Reclaimed keys per #2885).
        kv.emplace_back("cleanup-pending",
                        make_bool(hp->must_wait_reclaimed || hp->reclaimed_deferred_cleanup));
        (kv.emplace_back("schema-3272", make_int(aura::orch::kHostForgetWindowCloseIssue)),
         kv.emplace_back("schema-aura-orch-k-host-forget-window-close",
                         make_int(aura::orch::kHostForgetWindowCloseIssue)));
        (kv.emplace_back("issue-3272", make_int(aura::orch::kHostForgetWindowCloseIssue)),
         kv.emplace_back("signature-aura-orch-k-host-forget-window-close",
                         make_int(aura::orch::kHostForgetWindowCloseIssue)));
        kv.emplace_back("cleanup-pending-wired", make_int(1));
    }
    // Issue #3014: body try_acquire reject — keys only on reject
    // (zero extra hash keys on success / Soft ok path).
    if (hp->body_acquire_rejected()) {
        kv.emplace_back("body-acquire-rejected", make_bool(true));
        (kv.emplace_back("schema-3014", make_int(kLiteralNB)),
         kv.emplace_back("schema-body-acquire-rejected-compat", make_int(kLiteralNB)));
        (kv.emplace_back("issue-3014", make_int(kLiteralNB)),
         kv.emplace_back("signature-body-acquire-rejected-compat", make_int(kLiteralNB)));
        kv.emplace_back("body-acquire-rejected-wired", make_int(1));
        // Issue #3251: fiber alive / body did not run.
        if (aura::compiler::typed_audit::production_defaults_active()) {
            auto lidx = ev.push_string_heap("body-not-run");
            kv.emplace_back("lifecycle", make_string(lidx));
        }
        add_deny_class(kv, hp->body_deny_class(), {}, 0, /*emit_retry=*/false);
    }
    // Issue #4138: Scope-owned single join — after join_agent's
    // Done-path cleanup (and the #2970/#3051 auto-wait arm above),
    // retire reclaimable-clean husks ONCE under ScopeEnterGuard so
    // handles_ / specs_ / restart vectors match directory/find
    // emptiness (three-plane hygiene). Production only — the
    // compact gates on production_defaults_active, so Soft / Off
    // stay append-only (#3776 AC5). Pending (#2661/#3467) and live
    // slots never match the husk predicate. MUST run after the last
    // hp dereference: compact resizes handles_, invalidating hp.
    if (join_scope) {
        join_scope->compact_after_single_join();
    } else if (types::is_string(a[0])) {
        // Issue #4854: the join settled this name-table slot (Done
        // path cleanup ran, no pending flags). Retire the slot now
        // instead of waiting for the next resolve / put sweep so a
        // unique-name spawn+join loop stays flat. hp dies here — no
        // dereference may follow.
        (void)ev.agent_names_->retire_settled(heap_str_from(ev.string_heap_, a[0]));
    }
    // Issue #3216: name-table plane (production-only intern).
    add_identity_plane(kv, "name-table");
    strip_internal_join_markers(kv, debug_report); // Issue #4832
    return build_orch_hash(kv);
}
// Issue #5033: (orch:agent-wait-reclaimed name ...) drain.
template <typename AddFn>
void RegSplitParts::register_agent_wait_reclaimed_primitive(Evaluator& ev, AddFn& add) {
    auto build_orch_hash =
        [&ev](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
        return RegSplitParts::build_orch_hash(ev, kv);
    };
    auto orch_keyword_key = [&ev](const EvalValue& v) -> std::string {
        return RegSplitParts::orch_keyword_key(ev, v);
    };
    // Issue #2924: (orch:agent-wait-reclaimed name [:timeout-ms n])
    // Wait for still-running body after status=reclaimed; never frees
    // reservation on Timeout (#2661). Returns Invalid when not reclaimed.
    add("orch:agent-wait-reclaimed",
        [&ev, build_orch_hash, orch_keyword_key](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty()) {
                return make_primitive_error(ev.string_heap_, ev.error_values_,
                                            "orch:agent-wait-reclaimed: need name",
                                            ev.primitive_error_counter_ptr());
            }
            std::optional<std::uint64_t> timeout_ms;
            bool do_abandon = false;
            for (std::size_t i = 1; i + 1 < a.size(); i += 2) {
                auto k = orch_keyword_key(a[i]);
                if ((k == "timeout-ms" || k == "timeout_ms") && types::is_int(a[i + 1]))
                    timeout_ms = static_cast<std::uint64_t>(
                        std::max<std::int64_t>(0, types::as_int(a[i + 1])));
                if ((k == "abandon") && types::is_bool(a[i + 1]) && types::as_bool(a[i + 1]))
                    do_abandon = true;
            }
            aura::orch::AgentHandle* hp = nullptr;
            if (types::is_string(a[0])) {
                auto name = heap_str_from(ev.string_heap_, a[0]);
                // Issue #3463: route the second-wait through
                // resolve_aura_agent (already exists from #3442) so a
                // scope-spawn agent (plane B) is reachable by name after
                // join → Reclaimed / cleanup-pending. Name-table still
                // wins on same-name (per #3442 AC5); Soft/Off is a
                // pointer walk (zero new atomic on miss). No new query
                // key — reuse wait_reclaimed_* / reclaimed_abandon_total
                // / cleanup-pending. C++ hosts holding AgentScope::
                // handles_mut() still call ensure_reclaimed_cleanup /
                // wait_reclaimed_body directly.
                hp = resolve_aura_agent(ev, name);
            }
            if (!hp) {
                auto sidx = ev.push_string_heap("invalid");
                std::vector<std::pair<std::string, EvalValue>> kv = {
                    {"ok", make_bool(false)},
                    {"status", make_string(sidx)},
                    {"wait-us", make_int(0)},
                    {"still-running", make_bool(false)},
                    {"cleanup-completed", make_bool(false)},
                    {"schema", make_int(kLiteralOB)},
                    {"schema-2924", make_int(kLiteralOB)},
                    {"schema-schema-compat-ac", make_int(kLiteralOB)},
                    {"issue-2924", make_int(kLiteralOB)},
                    {"signature-schema-compat-k", make_int(kLiteralOB)},
                };
                return build_orch_hash(kv);
            }
            aura::serve::JoinStatus st_enum = aura::serve::JoinStatus::Invalid;
            std::uint64_t wait_us = 0;
            bool still_running = false;
            bool cleanup_completed = false;
            bool abandoned = false;
            if (do_abandon) {
                aura::orch::AbandonReclaimedOpts aopts;
                aopts.max_second_wait_ms = timeout_ms;
                auto ar = aura::orch::abandon_reclaimed(*hp, aopts);
                st_enum = ar.wait_status;
                wait_us = ar.wait_us;
                still_running = ar.still_running;
                cleanup_completed = (ar.outcome == aura::orch::AbandonReclaimedOutcome::Cleaned);
                abandoned = (ar.outcome == aura::orch::AbandonReclaimedOutcome::Abandoned);
                if (ar.outcome == aura::orch::AbandonReclaimedOutcome::Invalid)
                    st_enum = aura::serve::JoinStatus::Invalid;
            } else {
                auto wr = aura::orch::wait_reclaimed_body(*hp, timeout_ms);
                st_enum = wr.status;
                wait_us = wr.wait_us;
                still_running = wr.still_running;
                cleanup_completed = wr.cleanup_completed;
            }
            // Map status without embedding "JoinStatus::Ok)" substrings that
            // #2885 AC2 greps for in orch:agent-join Ok/Timeout hash growth.
            const char* st = "invalid";
            bool wait_ok = false;
            if (st_enum == aura::serve::JoinStatus::Ok) {
                st = "ok";
                wait_ok = true;
            } else if (st_enum == aura::serve::JoinStatus::Timeout) {
                st = "timeout";
            } else if (st_enum == aura::serve::JoinStatus::Cancelled) {
                st = "cancelled";
            } else if (st_enum == aura::serve::JoinStatus::Reclaimed) {
                st = "reclaimed";
            }
            if (abandoned)
                st = "abandoned";
            auto sidx = ev.push_string_heap(st);
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"ok", make_bool(wait_ok)},
                {"status", make_string(sidx)},
                {"wait-us", make_int(static_cast<std::int64_t>(wait_us))},
                {"still-running", make_bool(still_running)},
                {"cleanup-completed", make_bool(cleanup_completed)},
                {"schema", make_int(kLiteralOB)},
                {"schema-2924", make_int(kLiteralOB)},
                {"schema-schema-compat-ac", make_int(kLiteralOB)},
                {"issue-2924", make_int(kLiteralOB)},
                {"signature-schema-compat-k", make_int(kLiteralOB)},
                {"agent-wait-reclaimed-wired", make_int(1)},
            };
            if (do_abandon) {
                kv.emplace_back("abandoned", make_bool(abandoned));
                (kv.emplace_back("schema-3334", make_int(aura::orch::kReclaimedAbandonIssue)),
                 kv.emplace_back("schema-aura-orch-k-reclaimed-abandon",
                                 make_int(aura::orch::kReclaimedAbandonIssue)));
                (kv.emplace_back("issue-3334", make_int(aura::orch::kReclaimedAbandonIssue)),
                 kv.emplace_back("signature-aura-orch-k-reclaimed-abandon",
                                 make_int(aura::orch::kReclaimedAbandonIssue)));
            }
            return build_orch_hash(kv);
        });
}
// Issue #5033: (orch:scope-spawn name body ...) AgentScope supervision.
template <typename AddFn>
void RegSplitParts::register_scope_spawn_primitive(Evaluator& ev, AddFn& add) {
    auto build_orch_hash =
        [&ev](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
        return RegSplitParts::build_orch_hash(ev, kv);
    };
    auto orch_keyword_key = [&ev](const EvalValue& v) -> std::string {
        return RegSplitParts::orch_keyword_key(ev, v);
    };
    auto add_deny_class = [&ev](std::vector<std::pair<std::string, EvalValue>>& kv,
                                aura::orch::AgentDenyClass cls, std::string_view detail,
                                std::uint64_t retry_ms, bool emit_retry) {
        RegSplitParts::add_deny_class(ev, kv, cls, detail, retry_ms, emit_retry);
    };
    auto add_reclaimed_pending_lifecycle = [&ev](std::vector<std::pair<std::string, EvalValue>>& kv,
                                                 bool pending) {
        RegSplitParts::add_reclaimed_pending_lifecycle(ev, kv, pending);
    };
    auto parse_scope_addr_kw = [&ev](std::string_view k, const EvalValue& val, std::string& path,
                                     std::optional<std::int64_t>& child_index) -> bool {
        return RegSplitParts::parse_scope_addr_kw(ev, k, val, path, child_index);
    };
    auto resolve_scope_addr =
        [](aura::orch::AgentScope& root, const std::string& path,
           std::optional<std::int64_t> child_index) -> aura::orch::AgentScope* {
        return RegSplitParts::resolve_scope_addr(root, path, child_index);
    };
    auto make_scope_addr_fail = [&ev](int schema, const char* status, const char* error) {
        return RegSplitParts::make_scope_addr_fail(ev, schema, status, error);
    };
    // Issue #2588: Aura language surface for AgentScope supervision.
    // Per-Evaluator scope (not process-static — see agent_scope.h
    // g_evaluator_agent_scopes map). Mirrors Aura semantics:
    //   (orch:scope-spawn name body [:keepalive-ms n] [:max-no-yield-ms n] ...)
    //   (orch:scope-watch [:stall-ms n] [:policy 'cancel|'report-only|'restart-n]
    //                       [:max-restarts n] [:consecutive-stall-limit n])
    //   (orch:scope-join-all [:timeout-ms n] [:drain-ms n])
    //   (orch:scope-sweep-reclaimed-pending)  ; #3924
    //   (orch:scope-cancel-all)
    // MVP linter guard: scripts/coverage/modules/orch_mvp_scope.py still rejects
    // AgentRegistry / global_agent_registry. The scope map is just a
    // storage convenience; the AgentScope objects themselves are
    // per-Evaluator and do not become a global agent map.
    // Issue #2588 AC1: orch:scope-spawn name [body] [:keepalive-ms n]
    //   [:max-no-yield-ms n] ... → hash {ok, id, name, schema=2588, status}.
    // Body thunk is optional for MVP (empty body = supervised no-op);
    // closure-ID parsing mirrors orch:spawn-agent pattern.
    add("orch:scope-spawn",
        [&ev, build_orch_hash, orch_keyword_key, add_deny_class, add_reclaimed_pending_lifecycle,
         parse_scope_addr_kw, resolve_scope_addr,
         make_scope_addr_fail](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty() || !types::is_string(a[0])) {
                return make_primitive_error(
                    ev.string_heap_, ev.error_values_,
                    "orch:scope-spawn: usage (orch:scope-spawn name [body] [:kw val]…)",
                    ev.primitive_error_counter_ptr());
            }
            (void)orch_scheduler();
            auto& root =
                aura::orch::get_or_create_agent_scope(static_cast<void*>(&ev), orch_scheduler());
            auto name = heap_str_from(ev.string_heap_, a[0]);
            std::optional<std::uint64_t> cid;
            std::size_t i = 1;
            if (i < a.size() && types::is_closure(a[i])) {
                cid = types::as_closure_id(a[i]);
                ++i;
            }
            // Issue #2588: scope-spawn kw args (parallel to orch:spawn-agent).
            // Issue #3730: mailbox BP / producer / credit / attach parity —
            // omitted kwargs keep today's defaults (attach_mailbox=true,
            // high_water=256, no producer budget, no admit override).
            std::uint32_t keepalive_interval_ms = 0;
            std::uint32_t max_no_yield_ms = 0; // #2540
            bool attach_mailbox = true;
            std::size_t high_water = kTwoHundredFiftySix;
            std::optional<std::uint64_t> bp_admit_threshold{};
            std::string bp_scope_id{};
            std::uint32_t producer_bp_budget = 0;
            std::uint32_t mailbox_credit = 0;
            // Issue #3434: explicit tenant for this spawn. 0 = inherit
            // Evaluator capability tenant (fallback below).
            std::uint64_t tenant_id = 0;
            // Issue #3444: optional :path / :child-index. Omit → root.
            std::string addr_path;
            std::optional<std::int64_t> addr_child;
            std::uint64_t region_key = 0; // Issue #3728
            for (; i + 1 < a.size(); i += 2) {
                auto k = orch_keyword_key(a[i]);
                auto& val = a[i + 1];
                if (parse_scope_addr_kw(k, val, addr_path, addr_child)) {
                    continue;
                } else if ((k == "keepalive-interval-ms" || k == "keepalive_interval_ms") &&
                           types::is_int(val)) {
                    keepalive_interval_ms =
                        static_cast<std::uint32_t>(std::max<std::int64_t>(0, types::as_int(val)));
                } else if ((k == "max-no-yield-ms" || k == "max_no_yield_ms") &&
                           types::is_int(val)) {
                    max_no_yield_ms =
                        static_cast<std::uint32_t>(std::max<std::int64_t>(0, types::as_int(val)));
                } else if ((k == "attach-mailbox" || k == "attach_mailbox") &&
                           types::is_bool(val)) {
                    attach_mailbox = types::as_bool(val);
                } else if ((k == "high-water" || k == "high_water" || k == "mailbox-high-water") &&
                           types::is_int(val)) {
                    high_water =
                        static_cast<std::size_t>(std::max<std::int64_t>(1, types::as_int(val)));
                } else if ((k == "bp-admit-threshold" || k == "bp_admit_threshold") &&
                           types::is_int(val)) {
                    const auto raw = types::as_int(val);
                    if (raw >= 0)
                        bp_admit_threshold = static_cast<std::uint64_t>(raw);
                } else if ((k == "bp-scope-id" || k == "bp_scope_id") && types::is_string(val)) {
                    const auto sid = types::as_string_idx(val);
                    if (sid < ev.string_heap_.size())
                        bp_scope_id = ev.string_at(sid);
                } else if ((k == "producer-bp-budget" || k == "producer_bp_budget") &&
                           types::is_int(val)) {
                    producer_bp_budget =
                        static_cast<std::uint32_t>(std::max<std::int64_t>(0, types::as_int(val)));
                } else if ((k == "mailbox-credit" || k == "mailbox_credit") && types::is_int(val)) {
                    mailbox_credit =
                        static_cast<std::uint32_t>(std::max<std::int64_t>(0, types::as_int(val)));
                } else if ((k == "tenant-id" || k == "tenant_id") && types::is_int(val)) {
                    // Issue #3434: explicit tenant for this spawn. 0 →
                    // Evaluator capability tenant fallback below.
                    tenant_id =
                        static_cast<std::uint64_t>(std::max<std::int64_t>(0, types::as_int(val)));
                } else if ((k == "region-key" || k == "region_key") && types::is_int(val)) {
                    region_key =
                        static_cast<std::uint64_t>(std::max<std::int64_t>(0, types::as_int(val)));
                }
            }
            ScopeSpawnArgs st;
            st.name = std::move(name);
            st.cid = cid;
            st.keepalive_interval_ms = keepalive_interval_ms;
            st.max_no_yield_ms = max_no_yield_ms;
            st.attach_mailbox = attach_mailbox;
            st.high_water = high_water;
            st.bp_admit_threshold = bp_admit_threshold;
            st.bp_scope_id = std::move(bp_scope_id);
            st.producer_bp_budget = producer_bp_budget;
            st.mailbox_credit = mailbox_credit;
            st.tenant_id = tenant_id;
            st.addr_path = addr_path;
            st.addr_child = addr_child;
            st.region_key = region_key;
            if (auto err = RegSplitParts::scope_spawn_target(
                    ev, a, root, st, build_orch_hash, orch_keyword_key, parse_scope_addr_kw,
                    resolve_scope_addr, make_scope_addr_fail, add_deny_class,
                    add_reclaimed_pending_lifecycle)) {
                return *err;
            }
            auto& scope = *static_cast<aura::orch::AgentScope*>(st.scope_ptr);
            return RegSplitParts::scope_spawn_finish(
                ev, a, scope, st, build_orch_hash, add_deny_class, add_reclaimed_pending_lifecycle);
        });
}
// Issue #5033: orch:scope-spawn target resolution / name-occupancy deny phase.
template <typename Root, typename BuildOrchHash, typename OrchKeywordKey, typename ParseScopeAddr,
          typename ResolveScopeAddr, typename MakeScopeAddrFail, typename AddDenyClass,
          typename AddReclaimed>
std::optional<EvalValue> RegSplitParts::scope_spawn_target(
    Evaluator& ev, std::span<const EvalValue> a, Root& root, ScopeSpawnArgs& st,
    BuildOrchHash& build_orch_hash, OrchKeywordKey& orch_keyword_key,
    ParseScopeAddr& parse_scope_addr_kw, ResolveScopeAddr& resolve_scope_addr,
    MakeScopeAddrFail& make_scope_addr_fail, AddDenyClass& add_deny_class,
    AddReclaimed& add_reclaimed_pending_lifecycle) {
    auto& name = st.name;
    auto& addr_path = st.addr_path;
    auto& addr_child = st.addr_child;
    auto* target = resolve_scope_addr(root, addr_path, addr_child);
    if (!target) {
        aura::orch::g_orch_module_stats.scope_spawn_total.fetch_add(1, std::memory_order_relaxed);
        aura::orch::g_orch_module_stats.spawn_failures.fetch_add(1, std::memory_order_relaxed);
        return make_scope_addr_fail(kLiteralPB, "invalid-path",
                                    "orch:scope-spawn: unknown :path / :child-index");
    }
    st.scope_ptr = target;
    auto& scope = *target;
    // Issue #3727: production — a reclaimed-pending name-table slot
    // must not be shadowed by a live scope-spawn of the same name
    // (send would hit the pending mailbox first). Same deny class
    // as orch:spawn-agent (#3467). Soft/Off: skip (zero extra deny).
    // Issue #3925: also deny a *live* name-table occupancy (two live
    // same names: send hits table, directory shows Scope). Soft
    // keeps the historical pointer-walk (AC5).
    if (aura::compiler::typed_audit::production_defaults_active() && ev.agent_names_ &&
        !name.empty()) {
        if (auto* slot = ev.agent_names_->find(name); slot) {
            const bool pending = slot->must_wait_reclaimed || slot->reclaimed_deferred_cleanup;
            if (pending || slot->ok) {
                aura::orch::g_orch_module_stats.host_forget_reclaimed_risk_total.fetch_add(
                    1, std::memory_order_relaxed);
                auto ridx = ev.push_string_heap(name);
                auto eidx = ev.push_string_heap(
                    pending ? "orch:scope-spawn: name still reclaimed-pending — "
                              "wait_reclaimed_body or abandon_reclaimed required before reuse"
                            : "orch:scope-spawn: name live in name-table — join or stop "
                              "before scope-spawn of the same name");
                std::vector<std::pair<std::string, EvalValue>> rkv = {
                    {"ok", make_bool(false)},
                    {"id", make_int(0)},
                    {"name", make_string(ridx)},
                    {"schema", make_int(kLiteralPB)},
                    {"schema-2083", make_int(kLiteralQB)},
                    {"schema-schema-compat-k", make_int(kLiteralQB)},
                    {"schema-2161", make_int(kLiteralRB)},
                    {"schema-schema-compat-n", make_int(kLiteralRB)},
                    {"error", make_string(eidx)},
                    {"cleanup-pending", make_bool(pending)},
                };
                add_reclaimed_pending_lifecycle(rkv, pending);
                add_deny_class(rkv, aura::orch::AgentDenyClass::Other,
                               pending ? "name-reuse-while-reclaimed-pending"
                                       : "name-reuse-while-live-name-table",
                               0, /*emit_retry=*/false);
                return build_orch_hash(rkv);
            }
        }
    }
    return std::nullopt;
}
// Issue #5033: orch:scope-spawn body spec / spawn / result phase.
template <typename Scope, typename BuildOrchHash, typename AddDenyClass, typename AddReclaimed>
EvalValue RegSplitParts::scope_spawn_finish(Evaluator& ev, std::span<const EvalValue> a,
                                            Scope& scope, ScopeSpawnArgs& st,
                                            BuildOrchHash& build_orch_hash,
                                            AddDenyClass& add_deny_class,
                                            AddReclaimed& add_reclaimed_pending_lifecycle) {
    auto& name = st.name;
    auto& cid = st.cid;
    auto& attach_mailbox = st.attach_mailbox;
    auto& high_water = st.high_water;
    auto& keepalive_interval_ms = st.keepalive_interval_ms;
    auto& max_no_yield_ms = st.max_no_yield_ms;
    auto& bp_admit_threshold = st.bp_admit_threshold;
    auto& bp_scope_id = st.bp_scope_id;
    auto& producer_bp_budget = st.producer_bp_budget;
    auto& mailbox_credit = st.mailbox_credit;
    auto& tenant_id = st.tenant_id;
    auto& region_key = st.region_key;
    auto& addr_path = st.addr_path;
    auto& addr_child = st.addr_child;
    // Issue #4783: body outcome tally of the target scope.
    auto tally = scope_body_tally(static_cast<const void*>(&scope));
    const auto spawn_epoch = tally->reclaim_epoch.load(std::memory_order_acquire);
    // Issue #4842: scope-spawn from inside an agent body.
    // Issue #4853: the hold depth is a THREAD-local, but the body can
    // migrate to another worker across the join wait (the body yields
    // inside the soft orch window). On the new thread the depth reads
    // 0, so the child thought nobody held the apply gate and queued
    // for it -- while its own parent held it -> the parent's inner
    // scope-join-all timed out with err=0 ok=0 (and the 4-agent repro
    // hung). The per-FIBER soft-boundary flag follows the body across
    // the migration, so use it as well.
    // Issue #4842: and the inherited execution-context flag follows
    // the body across a fiber:spawn thread boundary (same helper).
    const bool nested_body = nested_body_context();
    // Issue #4858: shared per-attempt failure counter (RestartN
    // resets it before each re-spawn so a recovered child is not
    // reported as failed again).
    auto failure_count = std::make_shared<std::atomic<std::uint32_t>>(0);
    auto body = [&ev, cid, region_key, tally, spawn_epoch, nested_body, body_name = name,
                 failure_count, &scope]() {
        if (!cid)
            return;
        // Issue #4783: a non-Ok join already reclaimed this task
        // before it started — never run it late; report cancelled.
        if (tally->reclaim_epoch.load(std::memory_order_acquire) != spawn_epoch) {
            std::scoped_lock<std::mutex> lk(tally->mu);
            ++tally->cancelled;
            return;
        }
        // Issue #4724 / #4756: a body stopped by a cancel request
        // (orch:scope-cancel-all, fiber:cancel) unwinds with a
        // fiber-cancelled error. That is the requested outcome, not
        // a body failure: count it as cancelled so join-all stays
        // ok (#4783 partial is for bodies that failed on their own).
        const auto record_failure = [&tally, &body_name, &failure_count, &scope](std::string msg) {
            auto* self = aura::serve::g_current_fiber;
            const bool cancelled = self != nullptr && self->is_cancel_requested();
            bool fail_fast = false;
            {
                std::scoped_lock<std::mutex> lk(tally->mu);
                if (cancelled) {
                    ++tally->cancelled;
                } else {
                    // Issue #4858: a genuine body failure is restart fuel;
                    // a requested cancel is not.
                    failure_count->fetch_add(1, std::memory_order_acq_rel);
                    tally->attempt_errors += 1;
                    // Issue #4861: the LAST attempt decides - a later
                    // successful attempt removes the body again. Copy
                    // the message here: `msg` is moved into the
                    // attempt log right below.
                    auto fit = tally->failed_pos.find(body_name);
                    if (fit != tally->failed_pos.end()) {
                        tally->failed[fit->second].second = msg;
                    } else {
                        tally->failed_pos.emplace(body_name, tally->failed.size());
                        tally->failed.emplace_back(body_name, msg);
                    }
                    tally->errors.emplace_back(body_name, std::move(msg));
                    // Issue #4851: fail-fast for :on-join-fail "cancel" —
                    // cancel the siblings now instead of waiting for the
                    // whole batch join (and its timeout) to return.
                    fail_fast = scope.join_fail_fast_armed();
                }
            }
            if (fail_fast)
                scope.cancel_bodies_for_join_fail();
        };
        try {
            // Same per-Evaluator apply gate as orch:spawn-agent.
            // Issue #3728 / #4423: skip agent_apply_mu_ for disjoint
            // region keys only while ScopedParallel is on.
            if (auto fail = apply_spawn_closure_maybe_locked(ev, *cid, region_key, nested_body)) {
                record_failure(std::move(*fail));
            } else {
                std::scoped_lock<std::mutex> lk(tally->mu);
                ++tally->ok;
                // Issue #4861: the child recovered - drop its failure
                // from the final-failure set (the attempt log keeps it).
                auto fit = tally->failed_pos.find(body_name);
                if (fit != tally->failed_pos.end()) {
                    tally->failed[fit->second].first.clear(); // tombstone
                    tally->failed_pos.erase(fit);
                }
            }
        } catch (const std::exception& ex) {
            // [SILENCE-PRIM-#615]: agent body errors surface via
            // join/status (#4783: now counted, not dropped).
            record_failure(ex.what());
        } catch (...) {
            // [SILENCE-PRIM-#615]: non-std throw is counted as a
            // body error (#4783), surfaced via join err-count.
            record_failure("unknown-exception");
        }
    };
    aura::orch::AgentSpec spec;
    spec.name = name;
    spec.body = std::move(body);
    // Issue #4851: scope siblings that share the per-Evaluator apply
    // gate are serialized, so they must START in spawn order (the
    // LIFO deque ran the last-spawned body first, which hid a
    // failing first sibling behind the slow ones and made
    // :on-join-fail "cancel" wait for the whole :timeout-ms).
    // Region-keyed bodies (production region concurrency, #3728)
    // run in parallel and keep the round-robin dispatch.
    spec.start_fifo = (region_key == 0);
    // Issue #4725: pin the closure until the fiber body applies it
    // (the #4713 reclaim can otherwise erase it while it is pending).
    spec.body_evaluator = static_cast<void*>(&ev);
    spec.body_closure_id = cid.value_or(0);
    spec.body_failure_count = failure_count; // Issue #4858
    spec.attach_mailbox = attach_mailbox;
    spec.mailbox_high_water = high_water;
    spec.keepalive_interval_ms = keepalive_interval_ms;
    spec.max_no_yield_ms = max_no_yield_ms;
    spec.bp_admit_threshold = bp_admit_threshold; // Issue #3730 / #2591
    spec.bp_scope_id = std::move(bp_scope_id);    // empty → #3015 inherit
    spec.producer_bp_budget = producer_bp_budget;
    spec.mailbox_credit = mailbox_credit;
    // Issue #3434: tenant mandate — explicit :tenant-id wins, else
    // inherit the Evaluator capability tenant (mirrors orch:spawn-agent).
    // Issue #4017: same principal fence as orch:spawn-agent.
    {
        const auto caller = ev.capability_tenant_id();
        const auto requested = tenant_id;
        if (requested != 0 && !aura::orch::spawn_tenant_principal_allows(requested, caller)) {
            aura::orch::g_orch_module_stats.spawn_failures.fetch_add(1, std::memory_order_relaxed);
            aura::orch::g_orch_module_stats.scope_spawn_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
            aura::orch::emit_spawn_tenant_spoof_se(requested, caller);
            const auto err = aura::orch::spawn_tenant_spoof_error(requested, caller);
            auto nidx = ev.push_string_heap(name);
            auto eidx = ev.push_string_heap(err);
            std::vector<std::pair<std::string, EvalValue>> rkv = {
                {"ok", make_bool(false)},
                {"id", make_int(0)},
                {"name", make_string(nidx)},
                {"schema", make_int(kLiteralPB)},
                {"schema-2083", make_int(kLiteralQB)},
                {"schema-schema-compat-k", make_int(kLiteralQB)},
                {"schema-2161", make_int(kLiteralRB)},
                {"schema-schema-compat-n", make_int(kLiteralRB)},
                {"quota-exceeded", make_bool(false)},
                {"error", make_string(eidx)},
            };
            add_deny_class(rkv, aura::orch::AgentDenyClass::Other, "tenant-spoof", 0,
                           /*emit_retry=*/false);
            return build_orch_hash(rkv);
        }
    }
    spec.tenant_id = tenant_id != 0 ? tenant_id : ev.capability_tenant_id();
    // Issue #3803: persist :region-key on AgentSpec for join/workflow
    // isolation observe (TLS stamp during apply is #3728).
    spec.region_key = region_key;
    try {
        auto handle = scope.spawn(std::move(spec));
        // Issue #4590: handle is a by-value snapshot of the row
        // (reads faithful; cannot dangle on a later spawn). Issue #3366: extract
        // out_name (also used by the !ok branch) before the success
        // path's string_heap push.
        const std::string out_name = handle.name.empty() ? name : handle.name;
        const auto id = handle.id;
        // Issue #3366: AgentScope::spawn pushes failed handles (quota /
        // BP-admit / dangling scheduler) and returns a HardDeny
        // thread_local handle for concurrent-enter. None of those
        // throw — so without this check the Aura prim would emit
        // ok=#t with id=0 (or a stale id) and no deny_class /
        // quota_dimension. Mirror orch:spawn-agent (#2079/#3251) so
        // supervision-face Agents can branch on the same fields
        // (quota_exceeded / quota_dimension / deny_class / retry-after-ms).
        if (!handle.ok) {
            aura::orch::g_orch_module_stats.scope_spawn_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
            aura::orch::g_orch_module_stats.spawn_failures.fetch_add(1, std::memory_order_relaxed);
            const auto nidx = ev.push_string_heap(out_name);
            std::vector<std::pair<std::string, EvalValue>> qkv = {
                {"ok", make_bool(false)},
                {"id", make_int(0)},
                {"name", make_string(nidx)},
                {"quota-exceeded", make_bool(handle.quota_exceeded)},
                {"schema", make_int(kLiteralPB)},
                {"schema-2083", make_int(kLiteralQB)},
                {"schema-schema-compat-k", make_int(kLiteralQB)},
                {"schema-2161", make_int(kLiteralRB)},
                {"schema-schema-compat-n", make_int(kLiteralRB)},
                {"status",
                 [&] {
                     auto s = ev.push_string_heap("spawn-failed");
                     return make_string(s);
                 }()},
            };
            if (!handle.quota_dimension.empty()) {
                auto qidx = ev.push_string_heap(handle.quota_dimension);
                qkv.push_back({"quota-dimension", make_string(qidx)});
            }
            qkv.push_back({"quota-used", make_int(static_cast<std::int64_t>(handle.quota_used))});
            qkv.push_back({"quota-limit", make_int(static_cast<std::int64_t>(handle.quota_limit))});
            qkv.push_back(
                {"retry-after-ms", make_int(static_cast<std::int64_t>(handle.retry_after_ms))});
            if (!handle.error.empty()) {
                auto eidx = ev.push_string_heap(handle.error);
                qkv.push_back({"error", make_string(eidx)});
            }
            // Issue #3251 / #3777: prefer handle.deny_class when stamped
            // (ScheduleGate at spawn); else legacy qdim mapping.
            // same shape as orch:spawn-agent (#2079).
            const auto dcls = (handle.deny_class != aura::orch::AgentDenyClass::None)
                                  ? handle.deny_class
                                  : ((handle.quota_dimension == "mailbox-bp")
                                         ? aura::orch::AgentDenyClass::BpAdmit
                                         : aura::orch::AgentDenyClass::Quota);
            add_deny_class(qkv, dcls, handle.quota_dimension, handle.retry_after_ms,
                           /*emit_retry=*/false);
            return build_orch_hash(qkv);
        }
        const auto sidx = ev.push_string_heap(out_name);
        aura::orch::g_orch_module_stats.scope_spawn_total.fetch_add(1, std::memory_order_relaxed);
        std::vector<std::pair<std::string, EvalValue>> kv = {
            {"ok", make_bool(true)},
            {"id", make_int(static_cast<std::int64_t>(id))},
            {"name", make_string(sidx)},
            {"schema", make_int(kLiteralPB)},
            {"schema-2083", make_int(kLiteralQB)},
            {"schema-schema-compat-k", make_int(kLiteralQB)},
            {"schema-2161", make_int(kLiteralRB)},
            {"schema-schema-compat-n", make_int(kLiteralRB)},
            {"status",
             [&] {
                 auto s = ev.push_string_heap("ok");
                 return make_string(s);
             }()},
        };
        // Issue #3444: echo scope-path only when the caller
        // addressed a child. Omit-path keeps today's hash.
        if (!addr_path.empty() || addr_child.has_value()) {
            const std::string echoed = !addr_path.empty() ? addr_path : std::to_string(*addr_child);
            const auto pidx = ev.push_string_heap(echoed);
            kv.push_back({"scope-path", make_string(pidx)});
            kv.push_back({"schema-3444", make_int(aura::orch::kScopeChildAddressIssue)});
            kv.push_back({"schema-aura-orch-k-scope-child-address",
                          make_int(aura::orch::kScopeChildAddressIssue)});
        }
        return build_orch_hash(kv);
    } catch (...) {
        // [SILENCE-PRIM-#2588]: scope-spawn exceptions convert to
        // structured Aura error hash via OrchModuleStats bumps +
        // ok=false / status="spawn-failed" return (#1669 class B
        // intentional-state; not silent — counters + return path
        // both observable).
        aura::orch::g_orch_module_stats.scope_spawn_total.fetch_add(1, std::memory_order_relaxed);
        aura::orch::g_orch_module_stats.spawn_failures.fetch_add(1, std::memory_order_relaxed);
        std::vector<std::pair<std::string, EvalValue>> kv = {
            {"ok", make_bool(false)},
            {"schema", make_int(kLiteralPB)},
            {"status",
             [&] {
                 auto s = ev.push_string_heap("spawn-failed");
                 return make_string(s);
             }()},
        };
        return build_orch_hash(kv);
    }
}
// Issue #5033: (orch:scope-child ...) hierarchical AgentScope surface.
template <typename AddFn>
void RegSplitParts::register_scope_child_primitives(Evaluator& ev, AddFn& add) {
    auto build_orch_hash =
        [&ev](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
        return RegSplitParts::build_orch_hash(ev, kv);
    };
    auto orch_keyword_key = [&ev](const EvalValue& v) -> std::string {
        return RegSplitParts::orch_keyword_key(ev, v);
    };
    auto parse_scope_addr_kw = [&ev](std::string_view k, const EvalValue& val, std::string& path,
                                     std::optional<std::int64_t>& child_index) -> bool {
        return RegSplitParts::parse_scope_addr_kw(ev, k, val, path, child_index);
    };
    auto resolve_scope_addr =
        [](aura::orch::AgentScope& root, const std::string& path,
           std::optional<std::int64_t> child_index) -> aura::orch::AgentScope* {
        return RegSplitParts::resolve_scope_addr(root, path, child_index);
    };
    auto make_scope_addr_fail = [&ev](int schema, const char* status, const char* error) {
        return RegSplitParts::make_scope_addr_fail(ev, schema, status, error);
    };
    // Issue #2631: orch:scope-child — hierarchical AgentScope surface.
    // Requires an existing per-Evaluator scope (lazy get_or_create;
    // #2588 flat per-Evaluator scope). Calls AgentScope::spawn_child()
    // on the parent; child is owned by parent, cancel_all propagates
    // top-down. Soft / sandbox=off stays observe-only (never denies).
    // Not a global registry — linter orch_mvp_scope.py stays green
    // (hierarchical scope bound to per-Evaluator scope map, no process-wide
    // discoverable agent map). Issue #2537 is the C++ primitive.
    // Issue #3444: return child-index / scope-path (directory encoding)
    // so later orch:scope-spawn / watch / join-all / scope-resolve can
    // target the child. HardDeny stub and dangling scheduler → ok=#f.
    // Returns hash {ok, name, child-index, scope-path, schema=2631, …}.
    add("orch:scope-child",
        [&ev, build_orch_hash, orch_keyword_key, parse_scope_addr_kw, resolve_scope_addr,
         make_scope_addr_fail](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty() || !types::is_string(a[0])) {
                return make_primitive_error(ev.string_heap_, ev.error_values_,
                                            "orch:scope-child: usage (orch:scope-child name "
                                            "[:path p] [:child-index n])",
                                            ev.primitive_error_counter_ptr());
            }
            (void)orch_scheduler();
            auto& root =
                aura::orch::get_or_create_agent_scope(static_cast<void*>(&ev), orch_scheduler());
            auto name = heap_str_from(ev.string_heap_, a[0]);
            std::string addr_path;
            std::optional<std::int64_t> addr_child;
            for (std::size_t i = 1; i + 1 < a.size(); i += 2) {
                auto k = orch_keyword_key(a[i]);
                (void)parse_scope_addr_kw(k, a[i + 1], addr_path, addr_child);
            }
            auto* parent_ptr = resolve_scope_addr(root, addr_path, addr_child);
            if (!parent_ptr) {
                return make_scope_addr_fail(kLiteralSB, "invalid-path",
                                            "orch:scope-child: unknown :path / :child-index");
            }
            auto& parent = *parent_ptr;
            // Issue #3444: dead scheduler → structured fail (do not
            // report ok=#t, and do not create a dangling child).
            if (!parent.scheduler_alive()) {
                return make_scope_addr_fail(kLiteralSB, "scheduler-dangling",
                                            "orch:scope-child: Scheduler destroyed (#2782/#3444)");
            }
            try {
                const auto before = parent.child_count();
                auto& child = parent.spawn_child();
                // Issue #3444: HardDeny returns *this (parent stub).
                if (&child == &parent) {
                    return make_scope_addr_fail(
                        kLiteralSB, "hard-deny",
                        "orch:scope-child: concurrent hard deny (#2946/#3444)");
                }
                const auto idx = parent.child_count() > before ? before : parent.child_count();
                const std::string parent_path =
                    !addr_path.empty() ? addr_path
                                       : (addr_child.has_value() ? std::to_string(*addr_child)
                                                                 : std::string("root"));
                const auto spath = aura::orch::format_child_scope_path(parent_path, idx);
                const auto cidx = ev.push_string_heap(name);
                const auto pidx = ev.push_string_heap(spath);
                aura::orch::g_orch_module_stats.scope_child_total.fetch_add(
                    1, std::memory_order_relaxed);
                std::vector<std::pair<std::string, EvalValue>> kv = {
                    {"ok", make_bool(true)},
                    {"name", make_string(cidx)},
                    {"child-index", make_int(static_cast<std::int64_t>(idx))},
                    {"scope-path", make_string(pidx)},
                    {"schema", make_int(kLiteralSB)},
                    {"schema-2588", make_int(kLiteralPB)},
                    {"schema-schema-compat-x", make_int(kLiteralPB)},
                    {"schema-2537", make_int(kLiteralTB)},
                    {"schema-aura-orch-k-agent-scope-hierarchy", make_int(kLiteralTB)},
                    {"schema-3444", make_int(aura::orch::kScopeChildAddressIssue)},
                    {"schema-aura-orch-k-scope-child-address",
                     make_int(aura::orch::kScopeChildAddressIssue)},
                    {"issue-3444", make_int(aura::orch::kScopeChildAddressIssue)},
                    {"signature-aura-orch-k-scope-child-address",
                     make_int(aura::orch::kScopeChildAddressIssue)},
                    {"status",
                     [&] {
                         auto s = ev.push_string_heap("ok");
                         return make_string(s);
                     }()},
                };
                return build_orch_hash(kv);
            } catch (...) {
                // [SILENCE-PRIM-#2631]: scope-child failures surface as ok=false hash
                // (Agent-visible status); do not rethrow through prim dispatch.
                // (Mergebot already shipped this annotation in origin/main;
                // #2632 ship keeps the same wording rather than overwriting.)
                aura::orch::g_orch_module_stats.scope_child_total.fetch_add(
                    1, std::memory_order_relaxed);
                std::vector<std::pair<std::string, EvalValue>> kv = {
                    {"ok", make_bool(false)},
                    {"schema", make_int(kLiteralSB)},
                    {"status",
                     [&] {
                         auto s = ev.push_string_heap("scope-child-failed");
                         return make_string(s);
                     }()},
                };
                return build_orch_hash(kv);
            }
        });
}
// Issue #5033: (orch:scope-watch ...) liveness + RestartN.
template <typename AddFn>
void RegSplitParts::register_scope_watch_primitive(Evaluator& ev, AddFn& add) {
    auto build_orch_hash =
        [&ev](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
        return RegSplitParts::build_orch_hash(ev, kv);
    };
    auto orch_keyword_key = [&ev](const EvalValue& v) -> std::string {
        return RegSplitParts::orch_keyword_key(ev, v);
    };
    auto parse_scope_addr_kw = [&ev](std::string_view k, const EvalValue& val, std::string& path,
                                     std::optional<std::int64_t>& child_index) -> bool {
        return RegSplitParts::parse_scope_addr_kw(ev, k, val, path, child_index);
    };
    auto resolve_scope_addr =
        [](aura::orch::AgentScope& root, const std::string& path,
           std::optional<std::int64_t> child_index) -> aura::orch::AgentScope* {
        return RegSplitParts::resolve_scope_addr(root, path, child_index);
    };
    auto make_scope_addr_fail = [&ev](int schema, const char* status, const char* error) {
        return RegSplitParts::make_scope_addr_fail(ev, schema, status, error);
    };
    // Issue #2588 AC1 + AC4: orch:scope-watch — scope-level liveness + optional
    // RestartN. Maps to AgentScope::watch_all(stall_timeout_ms, AgentFailurePolicy).
    // Issue #2887: optional :on-backpressure / :bp-threshold for BP-storm
    // producer degrade (default ReportOnly — no behaviour change).
    // Returns hash {ok, alive, stalled, cancelled, done, closed,
    //                restart-count, bp-degraded, bp-cancelled, bp-throttled,
    //                schema=2588, schema-2887}.
    add("orch:scope-watch",
        [&ev, build_orch_hash, orch_keyword_key, parse_scope_addr_kw, resolve_scope_addr,
         make_scope_addr_fail](std::span<const EvalValue> a) -> EvalValue {
            (void)orch_scheduler();
            auto* root = aura::orch::find_agent_scope(static_cast<void*>(&ev));
            if (!root) {
                return make_primitive_error(
                    ev.string_heap_, ev.error_values_,
                    "orch:scope-watch: no scope (call orch:scope-spawn first)",
                    ev.primitive_error_counter_ptr());
            }
            aura::orch::AgentFailurePolicy policy{};
            std::uint32_t stall_ms = 0;
            std::string addr_path;
            std::optional<std::int64_t> addr_child;
            auto parse_action =
                [](std::string_view pol) -> std::optional<aura::orch::AgentFailureAction> {
                if (pol == "cancel")
                    return aura::orch::AgentFailureAction::Cancel;
                if (pol == "report-only" || pol == "report_only")
                    return aura::orch::AgentFailureAction::ReportOnly;
                if (pol == "restart-n" || pol == "restart_n")
                    return aura::orch::AgentFailureAction::RestartN;
                if (pol == "throttle")
                    return aura::orch::AgentFailureAction::Throttle;
                return std::nullopt;
            };
            for (std::size_t i = 0; i + 1 < a.size(); i += 2) {
                auto k = orch_keyword_key(a[i]);
                auto& val = a[i + 1];
                if (parse_scope_addr_kw(k, val, addr_path, addr_child)) {
                    continue;
                } else if ((k == "stall-ms" || k == "stall_ms") && types::is_int(val)) {
                    stall_ms =
                        static_cast<std::uint32_t>(std::max<std::int64_t>(0, types::as_int(val)));
                } else if ((k == "policy" || k == "on-stall" || k == "on_stall") &&
                           types::is_string(val)) {
                    auto pol = heap_str_from(ev.string_heap_, val);
                    if (auto a2 = parse_action(pol))
                        policy.on_stall = *a2;
                } else if ((k == "on-backpressure" || k == "on_backpressure") &&
                           types::is_string(val)) {
                    // Issue #2887: BP-storm producer degrade action.
                    auto pol = heap_str_from(ev.string_heap_, val);
                    if (auto a2 = parse_action(pol))
                        policy.on_backpressure = *a2;
                } else if ((k == "bp-threshold" || k == "bp_threshold") && types::is_int(val)) {
                    policy.bp_threshold =
                        static_cast<std::uint64_t>(std::max<std::int64_t>(0, types::as_int(val)));
                } else if ((k == "max-restarts" || k == "max_restarts") && types::is_int(val)) {
                    policy.max_restarts =
                        static_cast<std::uint32_t>(std::max<std::int64_t>(0, types::as_int(val)));
                } else if ((k == "consecutive-stall-limit" || k == "consecutive_stall_limit") &&
                           types::is_int(val)) {
                    policy.consecutive_stall_limit =
                        static_cast<std::uint32_t>(std::max<std::int64_t>(0, types::as_int(val)));
                } else if ((k == "restart-backoff-ms" || k == "restart_backoff_ms") &&
                           types::is_int(val)) {
                    policy.restart_backoff_ms =
                        static_cast<std::uint32_t>(std::max<std::int64_t>(0, types::as_int(val)));
                } else if ((k == "workflow" || k == "workflow-policy" || k == "workflow_policy") &&
                           types::is_hash(val)) {
                    // Issue #2843: apply orch:compose-workflow hash onto
                    // AgentFailurePolicy (scope-watch projection).
                    auto hidx = types::as_hash_idx(val);
                    std::scoped_lock hlock(ev.hash_tables_mutex());
                    if (hidx < g_hash_tables.size() && g_hash_tables[hidx]) {
                        auto* ht = g_hash_tables[hidx];
                        auto meta = ht->metadata();
                        auto keys = ht->keys();
                        auto vals = ht->values();
                        auto hcap = ht->capacity;
                        for (std::size_t si = 0; si < hcap; ++si) {
                            // Issue #4612: a deleted slot (tombstone) is not a live key.
                            if (!::aura::compiler::hash::hash_slot_is_live(meta[si]))
                                continue;
                            EvalValue ke{};
                            ke.val = keys[si];
                            EvalValue ve{};
                            ve.val = vals[si];
                            if (!types::is_string(ke))
                                continue;
                            auto ks = heap_str_from(ev.string_heap_, ke);
                            if ((ks == "policy" || ks == "on-stall") && types::is_string(ve)) {
                                auto pol = heap_str_from(ev.string_heap_, ve);
                                if (auto a2 = parse_action(pol))
                                    policy.on_stall = *a2;
                            } else if ((ks == "on-backpressure" || ks == "on_backpressure") &&
                                       types::is_string(ve)) {
                                auto pol = heap_str_from(ev.string_heap_, ve);
                                if (auto a2 = parse_action(pol))
                                    policy.on_backpressure = *a2;
                            } else if ((ks == "bp-threshold" || ks == "bp_threshold") &&
                                       types::is_int(ve)) {
                                policy.bp_threshold = static_cast<std::uint64_t>(
                                    std::max<std::int64_t>(0, types::as_int(ve)));
                            } else if (ks == "max-restarts" && types::is_int(ve)) {
                                policy.max_restarts = static_cast<std::uint32_t>(
                                    std::max<std::int64_t>(0, types::as_int(ve)));
                            } else if (ks == "consecutive-stall-limit" && types::is_int(ve)) {
                                policy.consecutive_stall_limit = static_cast<std::uint32_t>(
                                    std::max<std::int64_t>(0, types::as_int(ve)));
                            } else if (ks == "restart-backoff-ms" && types::is_int(ve)) {
                                policy.restart_backoff_ms = static_cast<std::uint32_t>(
                                    std::max<std::int64_t>(0, types::as_int(ve)));
                            }
                        }
                    }
                }
            }
            auto* scope = resolve_scope_addr(*root, addr_path, addr_child);
            if (!scope) {
                return make_scope_addr_fail(kLiteralPB, "invalid-path",
                                            "orch:scope-watch: unknown :path / :child-index");
            }
            const auto before_restart =
                aura::orch::g_orch_module_stats.agent_restart_total.load(std::memory_order_relaxed);
            const auto wr = scope->watch_all(stall_ms, policy);
            const auto after_restart =
                aura::orch::g_orch_module_stats.agent_restart_total.load(std::memory_order_relaxed);
            const auto restart_count =
                after_restart > before_restart
                    ? static_cast<std::uint64_t>(after_restart - before_restart)
                    : std::uint64_t{0};
            aura::orch::g_orch_module_stats.scope_watch_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
            aura::orch::g_orch_module_stats.scope_watch_restart_count.fetch_add(
                restart_count, std::memory_order_relaxed);
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"ok", make_bool(true)},
                {"alive", make_int(static_cast<std::int64_t>(wr.alive))},
                {"stalled", make_int(static_cast<std::int64_t>(wr.stalled))},
                {"cancelled", make_int(static_cast<std::int64_t>(wr.cancelled))},
                {"done", make_int(static_cast<std::int64_t>(wr.done))},
                {"closed", make_int(static_cast<std::int64_t>(wr.closed))},
                {"restart-count", make_int(static_cast<std::int64_t>(restart_count))},
                // Issue #2887: BP degrade snapshot from this watch pass.
                {"bp-degraded", make_int(static_cast<std::int64_t>(wr.bp_degraded))},
                {"bp-cancelled", make_int(static_cast<std::int64_t>(wr.bp_cancelled))},
                {"bp-throttled", make_int(static_cast<std::int64_t>(wr.bp_throttled))},
                {"on-backpressure",
                 [&] {
                     auto s = ev.push_string_heap(
                         aura::orch::agent_failure_action_name(policy.on_backpressure));
                     return make_string(s);
                 }()},
                {"policy",
                 [&] {
                     auto s = ev.push_string_heap(
                         aura::orch::agent_failure_action_name(policy.on_stall));
                     return make_string(s);
                 }()},
                {"schema", make_int(kLiteralPB)},
                {"schema-2161", make_int(kLiteralRB)},
                {"schema-schema-compat-n", make_int(kLiteralRB)},
                {"schema-2229", make_int(kLiteralUB)},
                {"schema-schema-compat-s", make_int(kLiteralUB)},
                {"schema-2887", make_int(kLiteralVB)},
                {"schema-schema-compat-ab", make_int(kLiteralVB)},
                {"issue-2887", make_int(kLiteralVB)},
                {"signature-schema-compat-j", make_int(kLiteralVB)},
                // Issue #3250: RestartN fuel vs skip (additive; append).
                {"restart-attempted", make_int(static_cast<std::int64_t>(wr.restart_attempted))},
                {"restart-skipped-no-spec",
                 make_int(static_cast<std::int64_t>(wr.restart_skipped_no_spec))},
                {"restart-ok", make_int(static_cast<std::int64_t>(wr.restart_ok))},
                {"schema-3250", make_int(aura::orch::kRestartNSpecBoundaryIssue)},
                {"schema-aura-orch-k-restart-n-spec-boundary",
                 make_int(aura::orch::kRestartNSpecBoundaryIssue)},
                {"issue-3250", make_int(aura::orch::kRestartNSpecBoundaryIssue)},
                {"signature-aura-orch-k-restart-n-spec-boundary",
                 make_int(aura::orch::kRestartNSpecBoundaryIssue)},
                {"restart-deferred-body-live",
                 make_int(static_cast<std::int64_t>(wr.restart_deferred_body_live))},
                {"restart-mailbox-dropped",
                 make_int(static_cast<std::int64_t>(wr.restart_mailbox_dropped))},
                {"schema-4003", make_int(aura::orch::kRestartNDrainBeforeReplaceIssue)},
                {"schema-aura-orch-k-restart-n-drain-before-replace",
                 make_int(aura::orch::kRestartNDrainBeforeReplaceIssue)},
                {"issue-4003", make_int(aura::orch::kRestartNDrainBeforeReplaceIssue)},
                {"signature-aura-orch-k-restart-n-drain-before-replace",
                 make_int(aura::orch::kRestartNDrainBeforeReplaceIssue)},
                // Issue #4022: RestartN spawn-admit deny (additive; append).
                {"restart-denied", make_int(static_cast<std::int64_t>(wr.restart_denied))},
                {"restart-deny-class",
                 [&] {
                     const char* nm =
                         aura::orch::agent_deny_class_name(scope->last_restart_deny_class());
                     auto s = ev.push_string_heap(nm ? nm : "");
                     return make_string(s);
                 }()},
                {"schema-4022", make_int(aura::orch::kRestartNSpawnAdmitDenyIssue)},
                {"schema-aura-orch-k-restart-n-spawn-admit-deny",
                 make_int(aura::orch::kRestartNSpawnAdmitDenyIssue)},
                {"issue-4022", make_int(aura::orch::kRestartNSpawnAdmitDenyIssue)},
                {"signature-aura-orch-k-restart-n-spawn-admit-deny",
                 make_int(aura::orch::kRestartNSpawnAdmitDenyIssue)},
            };
            return build_orch_hash(kv);
        });
}
// Issue #5033: (orch:scope-join-all ...) cancel + drain + release.
template <typename AddFn>
void RegSplitParts::register_scope_join_all_primitives(Evaluator& ev, AddFn& add) {
    auto build_orch_hash =
        [&ev](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
        return RegSplitParts::build_orch_hash(ev, kv);
    };
    auto orch_keyword_key = [&ev](const EvalValue& v) -> std::string {
        return RegSplitParts::orch_keyword_key(ev, v);
    };
    auto add_deny_class = [&ev](std::vector<std::pair<std::string, EvalValue>>& kv,
                                aura::orch::AgentDenyClass cls, std::string_view detail,
                                std::uint64_t retry_ms, bool emit_retry) {
        RegSplitParts::add_deny_class(ev, kv, cls, detail, retry_ms, emit_retry);
    };
    auto parse_scope_addr_kw = [&ev](std::string_view k, const EvalValue& val, std::string& path,
                                     std::optional<std::int64_t>& child_index) -> bool {
        return RegSplitParts::parse_scope_addr_kw(ev, k, val, path, child_index);
    };
    auto resolve_scope_addr =
        [](aura::orch::AgentScope& root, const std::string& path,
           std::optional<std::int64_t> child_index) -> aura::orch::AgentScope* {
        return RegSplitParts::resolve_scope_addr(root, path, child_index);
    };
    auto make_scope_addr_fail = [&ev](int schema, const char* status, const char* error) {
        return RegSplitParts::make_scope_addr_fail(ev, schema, status, error);
    };
    auto resolve_join_fail_policy =
        [](std::string_view name, std::optional<std::uint32_t> max_restarts,
           std::optional<aura::orch::AgentFailurePolicy>& out) -> std::optional<std::string> {
        return RegSplitParts::resolve_join_fail_policy(name, max_restarts, out);
    };
    add("orch:scope-join-all",
        [&ev, build_orch_hash, orch_keyword_key, parse_scope_addr_kw, resolve_scope_addr,
         make_scope_addr_fail, add_deny_class,
         resolve_join_fail_policy](std::span<const EvalValue> a) -> EvalValue {
            (void)orch_scheduler();
            auto* root = aura::orch::find_agent_scope(static_cast<void*>(&ev));
            if (!root) {
                return make_primitive_error(
                    ev.string_heap_, ev.error_values_,
                    "orch:scope-join-all: no scope (call orch:scope-spawn first)",
                    ev.primitive_error_counter_ptr());
            }
            aura::orch::JoinPolicy policy{};
            policy.drain_ms = aura::orch::kDefaultJoinDrainMs;
            std::optional<aura::orch::AgentFailurePolicy> fail_pol;
            std::string join_fail_name;
            std::optional<std::uint32_t> join_fail_max_restarts;
            std::string addr_path;
            std::optional<std::int64_t> addr_child;
            bool tree_join = false;
            bool caller_drain = false; // Issue #4724: explicit :drain-ms wins
            bool debug_report = false; // Issue #4832: :debug / :verbose
            for (std::size_t i = 0; i + 1 < a.size(); i += 2) {
                auto k = orch_keyword_key(a[i]);
                auto& val = a[i + 1];
                if (parse_scope_addr_kw(k, val, addr_path, addr_child)) {
                    continue;
                } else if ((k == "timeout-ms" || k == "timeout_ms") && types::is_int(val)) {
                    // Issue #4861: a negative :timeout-ms used to be clamped
                    // to 0, so a typo silently changed the deadline instead
                    // of reporting the bad argument.
                    if (types::as_int(val) < 0)
                        return make_primitive_error(
                            ev.string_heap_, ev.error_values_,
                            "orch:scope-join-all: :timeout-ms must not be negative",
                            ev.primitive_error_counter_ptr());
                    policy.primary_ms = static_cast<std::uint64_t>(types::as_int(val));
                } else if ((k == "drain-ms" || k == "drain_ms") && types::is_int(val)) {
                    policy.drain_ms =
                        static_cast<std::uint64_t>(std::max<std::int64_t>(0, types::as_int(val)));
                    caller_drain = true;
                } else if ((k == "wait-reclaimed-ms" || k == "wait_reclaimed_ms") &&
                           types::is_int(val)) {
                    policy.wait_reclaimed_ms =
                        static_cast<std::uint64_t>(std::max<std::int64_t>(0, types::as_int(val)));
                } else if (k == "on-join-fail" || k == "on_join_fail") {
                    // Issue #3208: explicit keyword → honor even ReportOnly.
                    // Issue #4861: the policy name may be a string OR a
                    // quoted symbol ('cancel). A value of any other type used
                    // to be IGNORED, so the policy silently degraded to
                    // report-only and the caller never learned the cancel
                    // strategy was not armed.
                    if (types::is_string(val) || types::is_symbol(val) || types::is_keyword(val)) {
                        join_fail_name = orch_keyword_key(val);
                        // A name that does not resolve must not fall through
                        // to the empty-name path (which is report-only).
                        if (join_fail_name.empty()) {
                            return make_primitive_error(
                                ev.string_heap_, ev.error_values_,
                                "orch:scope-join-all: :on-join-fail symbol is not resolvable",
                                ev.primitive_error_counter_ptr());
                        }
                    } else {
                        return make_primitive_error(
                            ev.string_heap_, ev.error_values_,
                            "orch:scope-join-all: :on-join-fail expects a policy name "
                            "(string or symbol: cancel / restart-n / throttle / report-only)",
                            ev.primitive_error_counter_ptr());
                    }
                } else if ((k == "max-restarts" || k == "max_restarts") && types::is_int(val)) {
                    // Issue #4858: join-all restart fuel (scope-watch parity).
                    // Issue #4861: a negative fuel count used to be clamped
                    // to 0 (a silent no-op restart) instead of reporting the
                    // bad argument.
                    if (types::as_int(val) < 0)
                        return make_primitive_error(
                            ev.string_heap_, ev.error_values_,
                            "orch:scope-join-all: :max-restarts must not be negative",
                            ev.primitive_error_counter_ptr());
                    join_fail_max_restarts = static_cast<std::uint32_t>(types::as_int(val));
                } else if ((k == "tree") && types::is_bool(val)) {
                    // Issue #3643: optional tree join — default local
                    // (#3496 AC1); true joins the whole subtree (AC2).
                    tree_join = types::as_bool(val);
                } else if ((k == "debug" || k == "verbose") && types::is_bool(val)) {
                    // Issue #4832: diagnostic view opt-in.
                    debug_report = types::as_bool(val);
                }
            }
            // Issue #4867: the parse loop above ignores a keyword whose
            // value has the wrong type and any unknown key. Validate the
            // pair list once so :timeout-ms "abc" / :timeot-ms are errors,
            // not silent defaults.
            for (std::size_t i = 0; i + 1 < a.size(); i += 2) {
                auto k = orch_keyword_key(a[i]);
                auto& val = a[i + 1];
                auto bad_type = [&](const char* name, const char* want) -> EvalValue {
                    return make_primitive_error(ev.string_heap_, ev.error_values_,
                                                std::string("orch:scope-join-all: :") + name +
                                                    " expects " + want,
                                                ev.primitive_error_counter_ptr());
                };
                if (k == "timeout-ms" || k == "timeout_ms") {
                    if (!types::is_int(val))
                        return bad_type("timeout-ms", "an integer");
                } else if (k == "drain-ms" || k == "drain_ms") {
                    if (!types::is_int(val))
                        return bad_type("drain-ms", "an integer");
                } else if (k == "wait-reclaimed-ms" || k == "wait_reclaimed_ms") {
                    if (!types::is_int(val))
                        return bad_type("wait-reclaimed-ms", "an integer");
                } else if (k == "max-restarts" || k == "max_restarts") {
                    if (!types::is_int(val))
                        return bad_type("max-restarts", "an integer");
                } else if (k == "on-join-fail" || k == "on_join_fail") {
                    if (!(types::is_string(val) || types::is_symbol(val) || types::is_keyword(val)))
                        return bad_type("on-join-fail", "a policy name");
                } else if (k == "tree" || k == "debug" || k == "verbose") {
                    if (!types::is_bool(val))
                        return bad_type("tree/debug", "a boolean");
                } else if (k == "path" || k == "scope-path" || k == "scope_path") {
                    if (!types::is_string(val))
                        return bad_type("path", "a string");
                } else if (k == "child-index" || k == "child_index") {
                    if (!types::is_int(val))
                        return bad_type("child-index", "an integer");
                } else {
                    return make_primitive_error(
                        ev.string_heap_, ev.error_values_,
                        std::string("orch:scope-join-all: unknown keyword :") + std::string(k),
                        ev.primitive_error_counter_ptr());
                }
            }
            if (auto msg =
                    resolve_join_fail_policy(join_fail_name, join_fail_max_restarts, fail_pol))
                return make_primitive_error(ev.string_heap_, ev.error_values_, *msg,
                                            ev.primitive_error_counter_ptr());
            // Issue #4724: :timeout-ms bounds the WHOLE call. Fold the
            // cancel/drain window into the caller deadline instead of
            // stacking the 2 s default after it (3000 ms -> 5002 ms). An
            // explicit :drain-ms keeps its own window (host opt-in).
            if (policy.primary_ms.has_value() && !caller_drain)
                policy.total_budget_ms = policy.primary_ms;
            ScopeJoinAllState st;
            st.root_ptr = static_cast<void*>(root);
            st.addr_path = addr_path;
            st.addr_child = addr_child;
            st.policy = policy;
            st.fail_pol = fail_pol;
            st.tree_join = tree_join;
            st.caller_drain = caller_drain;
            st.debug_report = debug_report;
            if (auto err = RegSplitParts::scope_join_all_exec(
                    ev, st, root, build_orch_hash, orch_keyword_key, parse_scope_addr_kw,
                    resolve_scope_addr, make_scope_addr_fail, add_deny_class,
                    resolve_join_fail_policy))
                return *err;
            return RegSplitParts::scope_join_all_result(ev, st);
        });
}
// Issue #5033: orch:scope-join-all join + body tally phase.
template <typename Root, typename BuildOrchHash, typename OrchKeywordKey, typename ParseScopeAddr,
          typename ResolveScopeAddr, typename MakeScopeAddrFail, typename AddDenyClass,
          typename ResolveJoinFailPolicy>
std::optional<EvalValue> RegSplitParts::scope_join_all_exec(
    Evaluator& ev, ScopeJoinAllState& st, Root* root, BuildOrchHash& build_orch_hash,
    OrchKeywordKey& orch_keyword_key, ParseScopeAddr& parse_scope_addr_kw,
    ResolveScopeAddr& resolve_scope_addr, MakeScopeAddrFail& make_scope_addr_fail,
    AddDenyClass& add_deny_class, ResolveJoinFailPolicy& resolve_join_fail_policy) {
    auto& policy = st.policy;
    auto& fail_pol = st.fail_pol;
    auto& tree_join = st.tree_join;
    auto& addr_path = st.addr_path;
    auto& addr_child = st.addr_child;
    auto* scope = resolve_scope_addr(*root, addr_path, addr_child);
    if (!scope) {
        return make_scope_addr_fail(kLiteralPB, "invalid-path",
                                    "orch:scope-join-all: unknown :path / :child-index");
    }
    // Issue #4851: arm fail-fast before the blocking batch join so
    // the first genuine body failure cancels its siblings while the
    // joiner is still waiting, instead of after the timeout.
    const bool join_fail_fast = aura::orch::resolve_on_join_fail(fail_pol ? &*fail_pol : nullptr) ==
                                aura::orch::AgentFailureAction::Cancel;
    if (join_fail_fast)
        scope->arm_join_fail_fast();
    // Issue #3643: :tree #t joins the whole subtree (default local,
    // #3496 AC1 — root join leaves descendants live).
    const auto jr = scope->join_all(policy, fail_pol, tree_join);
    if (join_fail_fast)
        scope->disarm_join_fail_fast();
    // Issue #4783: drain this scope's body outcome tally. Always
    // bump reclaim_epoch so a body that had not started (or that
    // finishes after drain) cannot pollute the next join — including
    // Ok+partial, where JoinStatus is Ok but some bodies failed.
    const auto body_tally_key = static_cast<const void*>(scope);
    auto body_tally = scope_body_tally(body_tally_key);
    body_tally->reclaim_epoch.fetch_add(1, std::memory_order_acq_rel);
    std::vector<std::pair<std::string, std::string>> body_errors;
    std::uint64_t body_ok_n = 0;
    std::uint64_t body_cancelled_n = 0;
    std::uint64_t attempt_errors = 0;
    {
        std::scoped_lock<std::mutex> lk(body_tally->mu);
        // Issue #4861: err-count / errors / status partial are driven
        // by the FINAL failures only; the attempt log (recovered
        // attempts included) is reported separately as attempt-errors.
        for (auto& fe : body_tally->failed) {
            if (!fe.first.empty())
                body_errors.emplace_back(fe.first, fe.second);
        }
        body_tally->failed.clear();
        body_tally->failed_pos.clear();
        attempt_errors = std::exchange(body_tally->attempt_errors, 0);
        body_tally->errors.clear();
        body_ok_n = std::exchange(body_tally->ok, 0);
        body_cancelled_n = std::exchange(body_tally->cancelled, 0);
    }
    // Issue #4115: join_all ran the end-of-join Reclaimed-pending
    // sweep (production; Soft / Off no-op). Capture the outcome
    // before the #3467 settled-drop retires the slot.
    const auto join_sweep = scope->last_sweep_reclaimed_pending();
    // Issue #3051: per-handle auto short-wait on the language
    // surface only (C++ join_all does not inject). Must run
    // before drop so handles_ are still live.
    const bool caller_passed_wait = policy.wait_reclaimed_ms.has_value();
    std::uint64_t auto_wait_us = 0;
    bool any_wait = false;
    bool any_wait_timeout = false;
    // Issue #3050: count per-handle flags before drop (batch
    // `status` remains the aggregate; these counts are additive).
    std::int64_t reclaimed_n = 0;
    std::int64_t must_wait_n = 0;
    std::int64_t reservation_held_n = 0;
    std::int64_t cleanup_pending_n = 0; // Issue #3272: SSOT second-wait owed
    auto per_handle = [&](aura::orch::AgentScope& s) {
        for (auto& hp : s.handles_mut()) {
            // Issue #3595 SSOT; #3923 skip if batch already waited.
            if (!hp.wait_reclaimed_used)
                auto_wait_us += aura::orch::maybe_auto_wait_reclaimed_production(
                    hp, caller_passed_wait, aura::orch::reclaimed_retry_budget_ms(policy.drain_ms));
            if (hp.wait_reclaimed_used)
                any_wait = true;
            if (hp.wait_reclaimed_timeout)
                any_wait_timeout = true;
            if (hp.reclaimed_deferred_cleanup ||
                (hp.fiber && hp.fiber->is_reclaimed() && !hp.fiber->is_done()))
                ++reclaimed_n;
            if (hp.must_wait_reclaimed)
                ++must_wait_n;
            if (hp.reserved_memory_bytes != 0)
                ++reservation_held_n;
            if (hp.must_wait_reclaimed || hp.reclaimed_deferred_cleanup)
                ++cleanup_pending_n;
        }
    };
    per_handle(*scope);
    if (tree_join) {
        // Issue #3643: same per-handle pass across descendants,
        // same walk order as the tree join.
        const auto walk_tree = [&](auto&& self, aura::orch::AgentScope& s) -> void {
            for (std::size_t ci = 0; ci < s.child_count(); ++ci) {
                per_handle(s.child_at(ci));
                self(self, s.child_at(ci));
            }
        };
        walk_tree(walk_tree, *scope);
    }
    // Issue #3208: capture before drop (empty join drops the slot).
    const auto join_fail_effective = scope->last_on_join_fail_effective();
    const auto join_fail_taken = scope->last_join_fail_action_taken();
    const auto restart_attempted = scope->last_restart_attempted();
    const auto restart_skipped = scope->last_restart_skipped_no_spec();
    const auto restart_ok = scope->last_restart_ok();
    const auto restart_denied = scope->last_restart_denied();
    const auto restart_exhausted = scope->last_restart_exhausted();
    const auto restart_deny_cls = scope->last_restart_deny_class();
    // Issue #3803: observe isolation from specs_ region_keys BEFORE
    // drop (join/workflow hash additive; Soft/single unchanged).
    const auto iso_obs = scope->observe_isolation();
    if (iso_obs.region_key_missing) {
        aura::serve::parallel_orch::g_parallel_orch_stats.region_key_missing_serialized_total
            .fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #2588 comment-vs-code contract, closed by #3467
    // (option B1, strict): after join_all the per-Evaluator slot
    // is dropped so the next scope-spawn creates a fresh tree —
    // but ONLY when every handle is settled: no live body fiber
    // and no pending Reclaimed flags (must_wait_reclaimed /
    // reclaimed_deferred_cleanup). Pending handles stay (never
    // cleared, #2661); directory / scope-resolve remain
    // authoritative until ensure_reclaimed_cleanup /
    // abandon_reclaimed / body exit. Issue #3444: only drop the
    // Evaluator slot when joining the root. Joining a child must
    // not discard the parent tree.
    // Issue #3496: settled means the TREE (root + descendants),
    // not only this layer's handles_ — empty root + live child
    // used to drop_agent_scope and ~AgentScope tore down the
    // child fibers. join_all stays local; drop sees tree_settled.
    // Issue #3671: tree_settled was computed for the drop gate and
    // thrown away — the Agent hash said ok=#t while descendants
    // still lived (three-plane collision with directory /
    // scope-resolve). Publish it additively + production
    // fail-closed on non-tree joins with live descendants (Soft:
    // observe-only — bools populate, no deny intern).
    const bool tree_settled_now = scope->tree_settled();
    const bool descendants_live = !tree_settled_now && scope->child_count() > 0;
    const bool join_guard_deny =
        descendants_live && !tree_join && aura::compiler::typed_audit::production_defaults_active();
    // Issue #5103: do not drop the per-Evaluator scope when the tree
    // settles. A second join / watch / cancel used to raise "no scope".
    // Finished handles are released; the empty scope stays registered
    // and later joins return an idle status. ~Evaluator still drops it.
    if (scope == root && tree_settled_now)
        scope->release_settled_members();
    st.scope_ptr = scope;
    st.jr = jr;
    st.body_errors = std::move(body_errors);
    st.body_ok_n = body_ok_n;
    st.body_cancelled_n = body_cancelled_n;
    st.attempt_errors = attempt_errors;
    st.auto_wait_us = auto_wait_us;
    st.any_wait = any_wait;
    st.any_wait_timeout = any_wait_timeout;
    st.reclaimed_n = reclaimed_n;
    st.must_wait_n = must_wait_n;
    st.reservation_held_n = reservation_held_n;
    st.cleanup_pending_n = cleanup_pending_n;
    st.join_fail_effective = join_fail_effective;
    st.join_fail_taken = join_fail_taken;
    st.restart_attempted = restart_attempted;
    st.restart_skipped = restart_skipped;
    st.restart_ok = restart_ok;
    st.restart_denied = restart_denied;
    st.restart_exhausted = restart_exhausted;
    st.restart_deny_cls = restart_deny_cls;
    st.join_sweep = join_sweep;
    st.iso_obs = iso_obs;
    st.tree_settled_now = tree_settled_now;
    st.descendants_live = descendants_live;
    st.join_guard_deny = join_guard_deny;
    return std::nullopt;
}
// Issue #5033: orch:scope-join-all result hash projection phase.
EvalValue RegSplitParts::scope_join_all_result(Evaluator& ev, ScopeJoinAllState& state) {
    auto* scope = static_cast<aura::orch::AgentScope*>(state.scope_ptr);
    auto& jr = state.jr;
    auto& body_errors = state.body_errors;
    auto& policy = state.policy;
    auto& fail_pol = state.fail_pol;
    auto& tree_join = state.tree_join;
    auto& debug_report = state.debug_report;
    auto& body_ok_n = state.body_ok_n;
    auto& body_cancelled_n = state.body_cancelled_n;
    auto& attempt_errors = state.attempt_errors;
    auto& auto_wait_us = state.auto_wait_us;
    auto& any_wait = state.any_wait;
    auto& any_wait_timeout = state.any_wait_timeout;
    auto& reclaimed_n = state.reclaimed_n;
    auto& must_wait_n = state.must_wait_n;
    auto& reservation_held_n = state.reservation_held_n;
    auto& cleanup_pending_n = state.cleanup_pending_n;
    auto& join_fail_effective = state.join_fail_effective;
    auto& join_fail_taken = state.join_fail_taken;
    auto& restart_attempted = state.restart_attempted;
    auto& restart_skipped = state.restart_skipped;
    auto& restart_ok = state.restart_ok;
    auto& restart_denied = state.restart_denied;
    auto& restart_exhausted = state.restart_exhausted;
    auto& restart_deny_cls = state.restart_deny_cls;
    auto& join_sweep = state.join_sweep;
    auto& iso_obs = state.iso_obs;
    auto& tree_settled_now = state.tree_settled_now;
    auto& descendants_live = state.descendants_live;
    auto& join_guard_deny = state.join_guard_deny;
    auto build_orch_hash =
        [&ev](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
        return RegSplitParts::build_orch_hash(ev, kv);
    };
    auto add_deny_class = [&ev](std::vector<std::pair<std::string, EvalValue>>& kv,
                                aura::orch::AgentDenyClass cls, std::string_view detail,
                                std::uint64_t retry_ms, bool emit_retry) {
        RegSplitParts::add_deny_class(ev, kv, cls, detail, retry_ms, emit_retry);
    };
    const char* st = "ok";
    switch (jr.status) {
        case aura::serve::JoinStatus::Ok:
            st = "ok";
            break;
        case aura::serve::JoinStatus::Timeout:
            st = "timeout";
            break;
        case aura::serve::JoinStatus::Cancelled:
            st = "cancelled";
            break;
        case aura::serve::JoinStatus::Invalid:
            st = "invalid";
            break;
        case aura::serve::JoinStatus::Reclaimed:
            st = "reclaimed";
            break;
    }
    // Issue #4783: every fiber finished but some bodies failed →
    // partial (supervise-batch vocabulary), never a silent ok.
    const bool body_failed = !body_errors.empty();
    if (jr.status == aura::serve::JoinStatus::Ok && body_failed)
        st = "partial";
    const auto sidx = ev.push_string_heap(st);
    const auto fail_eff_idx =
        ev.push_string_heap(aura::orch::on_join_fail_action_name(join_fail_effective));
    aura::orch::g_orch_module_stats.scope_join_all_total.fetch_add(1, std::memory_order_relaxed);
    // errors: list of (name . message), spawn-completion order.
    EvalValue body_errors_list = make_void();
    for (auto it = body_errors.rbegin(); it != body_errors.rend(); ++it) {
        const auto n_idx = ev.push_string_heap(it->first);
        const auto m_idx = ev.push_string_heap(it->second);
        const auto cell = ev.push_pair(make_string(n_idx), make_string(m_idx));
        const auto lst = ev.push_pair(types::make_pair(cell), body_errors_list);
        body_errors_list = types::make_pair(lst);
    }
    std::vector<std::pair<std::string, EvalValue>> kv = {
        {"ok",
         make_bool(jr.status == aura::serve::JoinStatus::Ok && !join_guard_deny && !body_failed)},
        {"status", make_string(sidx)},
        {"err-count", make_int(static_cast<std::int64_t>(body_errors.size()))},
        {"body-ok-count", make_int(static_cast<std::int64_t>(body_ok_n))},
        {"cancelled-count", make_int(static_cast<std::int64_t>(body_cancelled_n))},
        {"errors", body_errors_list},
        {"wait-us", make_int(static_cast<std::int64_t>(jr.wait_us + auto_wait_us))},
        {"drain-ms", make_int(static_cast<std::int64_t>(policy.drain_ms))},
        {"schema", make_int(kLiteralPB)},
        {"schema-2083", make_int(kLiteralQB)},
        {"schema-schema-compat-k", make_int(kLiteralQB)},
        {"schema-2153", make_int(aura::orch::kJoinDrainTimeoutIssue)},
        {"schema-aura-orch-k-join-drain-timeout", make_int(aura::orch::kJoinDrainTimeoutIssue)},
        // Issue #3050: aggregate status is not per-agent. Counts
        // tell supervisors how many handles actually deferred.
        {"reclaimed-count", make_int(reclaimed_n)},
        {"must-wait-count", make_int(must_wait_n)},
        {"reservation-held-count", make_int(reservation_held_n)},
        // Issue #3272: cleanup-pending-count = handles that still
        // owe the SSOT second-wait (ensure_reclaimed_cleanup /
        // wait_reclaimed_body) after auto-wait Timeout. Additive
        // next to must-wait-count; Soft / explicit wait stay 0.
        {"cleanup-pending-count", make_int(cleanup_pending_n)},
        {"schema-3272", make_int(aura::orch::kHostForgetWindowCloseIssue)},
        {"schema-aura-orch-k-host-forget-window-close",
         make_int(aura::orch::kHostForgetWindowCloseIssue)},
        {"issue-3272", make_int(aura::orch::kHostForgetWindowCloseIssue)},
        {"signature-aura-orch-k-host-forget-window-close",
         make_int(aura::orch::kHostForgetWindowCloseIssue)},
        {"cleanup-pending-count-wired", make_int(1)},
        {"schema-3050", make_int(kLiteralWB)},
        {"schema-cleanup-pending-count-wired-compat", make_int(kLiteralWB)},
        {"issue-3050", make_int(kLiteralWB)},
        {"signature-cleanup-pending-count-wired-compat", make_int(kLiteralWB)},
        {"scope-join-per-handle-wired", make_int(1)},
        // Issue #3051: per-handle auto-wait flags (authoritative
        // vs aggregate status). Soft / explicit wait stay 0.
        {"wait-reclaimed", make_bool(any_wait)},
        {"wait-timeout", make_bool(any_wait_timeout)},
        {"schema-3051", make_int(kLiteralMB)},
        {"schema-must-wait-reclaimed-wired-compat", make_int(kLiteralMB)},
        {"issue-3051", make_int(kLiteralMB)},
        {"signature-must-wait-reclaimed-wired-compat", make_int(kLiteralMB)},
        {"join-auto-wait-reclaimed-wired", make_int(1)},
        // Issue #3208: production default on_join_fail Cancel when
        // :on-join-fail omitted. Soft / explicit report-only stay
        // report-only. last_* captured before drop.
        {"on-join-fail-effective", make_string(fail_eff_idx)},
        {"join-fail-action-taken", make_int(static_cast<std::int64_t>(join_fail_taken))},
        {"schema-3208", make_int(aura::orch::kJoinFailProductionDefaultIssue)},
        {"schema-aura-orch-k-join-fail-production-default",
         make_int(aura::orch::kJoinFailProductionDefaultIssue)},
        {"issue-3208", make_int(aura::orch::kJoinFailProductionDefaultIssue)},
        {"signature-aura-orch-k-join-fail-production-default",
         make_int(aura::orch::kJoinFailProductionDefaultIssue)},
        {"join-fail-production-default-wired", make_int(1)},
        // Issue #3250: RestartN fuel vs skip (additive; append).
        {"restart-attempted", make_int(static_cast<std::int64_t>(restart_attempted))},
        {"restart-skipped-no-spec", make_int(static_cast<std::int64_t>(restart_skipped))},
        {"restart-ok", make_int(static_cast<std::int64_t>(restart_ok))},
        // Issue #4858: restart fuel visibility — never a silent no-op.
        {"restart-max", make_int(static_cast<std::int64_t>(fail_pol ? fail_pol->max_restarts : 0))},
        {"restart-exhausted", make_int(static_cast<std::int64_t>(restart_exhausted))},
        // Issue #4861: attempt errors (recovered attempts included) are
        // counted separately from the final failures in err-count.
        {"attempt-errors", make_int(static_cast<std::int64_t>(attempt_errors))},
        {"schema-3250", make_int(aura::orch::kRestartNSpecBoundaryIssue)},
        {"schema-aura-orch-k-restart-n-spec-boundary",
         make_int(aura::orch::kRestartNSpecBoundaryIssue)},
        {"issue-3250", make_int(aura::orch::kRestartNSpecBoundaryIssue)},
        {"signature-aura-orch-k-restart-n-spec-boundary",
         make_int(aura::orch::kRestartNSpecBoundaryIssue)},
        // Issue #3643: tree join flag + stamp (additive; append).
        {"tree", make_bool(tree_join)},
        {"schema-3643", make_int(aura::orch::kJoinAllTreeJoinIssue)},
        {"schema-aura-orch-k-join-all-tree-join", make_int(aura::orch::kJoinAllTreeJoinIssue)},
        {"issue-3643", make_int(aura::orch::kJoinAllTreeJoinIssue)},
        {"signature-aura-orch-k-join-all-tree-join", make_int(aura::orch::kJoinAllTreeJoinIssue)},
        // Issue #3671: blame fields for the local-join residual —
        // production + !tree + live descendants flips ok=#f with
        // deny-class=other / deny-detail=descendants-live (#3251).
        {"tree-settled", make_bool(tree_settled_now)},
        {"descendants-live", make_bool(descendants_live)},
        // Issue #4022: RestartN spawn-admit deny (additive; append).
        {"restart-denied", make_int(static_cast<std::int64_t>(restart_denied))},
        {"restart-deny-class",
         [&] {
             const char* nm = aura::orch::agent_deny_class_name(restart_deny_cls);
             auto s = ev.push_string_heap(nm ? nm : "");
             return make_string(s);
         }()},
        {"schema-4022", make_int(aura::orch::kRestartNSpawnAdmitDenyIssue)},
        {"schema-aura-orch-k-restart-n-spawn-admit-deny",
         make_int(aura::orch::kRestartNSpawnAdmitDenyIssue)},
        {"issue-4022", make_int(aura::orch::kRestartNSpawnAdmitDenyIssue)},
        {"signature-aura-orch-k-restart-n-spawn-admit-deny",
         make_int(aura::orch::kRestartNSpawnAdmitDenyIssue)},
        // Issue #4115: end-of-join sweep outcome (additive; Soft /
        // Off stay 0). Live Reclaimed bodies stay still-pending
        // (#2661) — observable without an explicit
        // orch:scope-sweep-reclaimed-pending call.
        {"swept-cleaned", make_int(static_cast<std::int64_t>(join_sweep.cleaned))},
        {"swept-still-pending", make_int(static_cast<std::int64_t>(join_sweep.still_pending))},
        {"schema-4115", make_int(aura::orch::kJoinAllSweepReclaimedPendingIssue)},
        {"schema-aura-orch-k-join-all-sweep-reclaimed-pending",
         make_int(aura::orch::kJoinAllSweepReclaimedPendingIssue)},
        {"issue-4115", make_int(aura::orch::kJoinAllSweepReclaimedPendingIssue)},
        {"signature-aura-orch-k-join-all-sweep-reclaimed-pending",
         make_int(aura::orch::kJoinAllSweepReclaimedPendingIssue)},
        {"join-all-sweep-reclaimed-wired", make_int(1)},
    };
    // Issue #3803: additive isolation-level / region-key-missing
    // on join hash (existing counter OK; no new query key name).
    {
        const char* iso_cstr =
            aura::serve::parallel_orch::isolation_level_cstr(iso_obs.decision.level);
        const auto iso_sidx = ev.push_string_heap(iso_cstr);
        kv.push_back({"isolation-level", make_string(iso_sidx)});
        kv.push_back({"isolation-level-wired", make_int(1)});
        kv.push_back({"region-key-missing", make_bool(iso_obs.region_key_missing)});
        kv.push_back(
            {"region-key-missing-serialized", make_int(iso_obs.region_key_missing ? 1 : 0)});
        kv.push_back({"distinct-region-keys", make_int(static_cast<std::int64_t>(
                                                  iso_obs.decision.distinct_nonzero_region_keys))});
        kv.push_back({"schema-3803", make_int(aura::orch::kAgentScopeRegionKeyIsolationIssue)});
        kv.push_back({"schema-aura-orch-k-agent-scope-region-key-isolation",
                      make_int(aura::orch::kAgentScopeRegionKeyIsolationIssue)});
        kv.push_back({"issue-3803", make_int(aura::orch::kAgentScopeRegionKeyIsolationIssue)});
        kv.push_back({"signature-aura-orch-k-agent-scope-region-key-isolation",
                      make_int(aura::orch::kAgentScopeRegionKeyIsolationIssue)});
    }
    // Issue #3671: production guard — see the kv fields above.
    if (join_guard_deny)
        add_deny_class(kv, aura::orch::AgentDenyClass::Other, "descendants-live",
                       /*retry_ms=*/0,
                       /*emit_retry=*/false);
    strip_internal_join_markers(kv, debug_report); // Issue #4832
    return build_orch_hash(kv);
}
// Issue #5033: scope sweep / cancel-all / resolve.
template <typename AddFn>
void RegSplitParts::register_scope_lifecycle_primitives(Evaluator& ev, AddFn& add) {
    auto build_orch_hash =
        [&ev](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
        return RegSplitParts::build_orch_hash(ev, kv);
    };
    auto orch_keyword_key = [&ev](const EvalValue& v) -> std::string {
        return RegSplitParts::orch_keyword_key(ev, v);
    };
    auto add_identity_plane = [&ev](std::vector<std::pair<std::string, EvalValue>>& kv,
                                    const char* plane) {
        RegSplitParts::add_identity_plane(ev, kv, plane);
    };
    auto add_reclaimed_pending_lifecycle = [&ev](std::vector<std::pair<std::string, EvalValue>>& kv,
                                                 bool pending) {
        RegSplitParts::add_reclaimed_pending_lifecycle(ev, kv, pending);
    };
    auto parse_scope_addr_kw = [&ev](std::string_view k, const EvalValue& val, std::string& path,
                                     std::optional<std::int64_t>& child_index) -> bool {
        return RegSplitParts::parse_scope_addr_kw(ev, k, val, path, child_index);
    };
    auto resolve_scope_addr =
        [](aura::orch::AgentScope& root, const std::string& path,
           std::optional<std::int64_t> child_index) -> aura::orch::AgentScope* {
        return RegSplitParts::resolve_scope_addr(root, path, child_index);
    };
    auto make_scope_addr_fail = [&ev](int schema, const char* status, const char* error) {
        return RegSplitParts::make_scope_addr_fail(ev, schema, status, error);
    };
    // Issue #4300: belt reject at body entry is a committed state, not an
    // alive-window transient. scope-resolve shares the directory projection
    // (one string, same key the join hash already emits); production-only
    // intern so Soft / Off pay zero extra (one defaults load).
    auto add_body_not_run_lifecycle = [&ev](std::vector<std::pair<std::string, EvalValue>>& kv,
                                            bool rejected) {
        if (!rejected)
            return;
        if (!aura::compiler::typed_audit::production_defaults_active())
            return;
        auto lidx = ev.push_string_heap("body-not-run");
        kv.emplace_back("lifecycle", make_string(lidx));
        (kv.emplace_back("schema-3251", make_int(aura::orch::kAgentDenyClassIssue)),
         kv.emplace_back("schema-aura-orch-k-agent-deny-class",
                         make_int(aura::orch::kAgentDenyClassIssue)));
    };
    // Issue #3924: Aura vector sweep of Scope-owned Reclaimed-pending
    // (C++ AgentScope::sweep_reclaimed_pending). No new query:* key.
    // Soft/Off: sweep is production-gated no-op. Still-running stays #2661.
    add("orch:scope-sweep-reclaimed-pending",
        [&ev, build_orch_hash, orch_keyword_key, parse_scope_addr_kw, resolve_scope_addr,
         make_scope_addr_fail](std::span<const EvalValue> a) -> EvalValue {
            std::string addr_path;
            std::optional<std::int64_t> addr_child;
            for (std::size_t i = 0; i + 1 < a.size(); i += 2) {
                auto k = orch_keyword_key(a[i]);
                (void)parse_scope_addr_kw(k, a[i + 1], addr_path, addr_child);
            }
            auto* root = aura::orch::find_agent_scope(static_cast<void*>(&ev));
            if (!root) {
                std::vector<std::pair<std::string, EvalValue>> kv = {
                    {"ok", make_bool(true)},        {"cleaned", make_int(0)},
                    {"still-pending", make_int(0)}, {"skipped", make_int(0)},
                    {"wait-us", make_int(0)},       {"schema", make_int(kLiteralXB)},
                };
                return build_orch_hash(kv);
            }
            auto* scope = resolve_scope_addr(*root, addr_path, addr_child);
            if (!scope) {
                return make_scope_addr_fail(kLiteralXB, "invalid-path",
                                            "orch:scope-sweep-reclaimed-pending: unknown :path");
            }
            const auto sw = scope->sweep_reclaimed_pending();
            // Issue #4444: sweep compacted this scope. A marked batch
            // child that is now idle is dropped by its parent. parent()
            // releases the child guard before the erase. Root has no
            // parent; its sweep already retired idle ephemeral children.
            // Do not use `scope` after the retire.
            if (auto* parent = scope->parent())
                parent->retire_idle_ephemeral_child(scope);
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"ok", make_bool(true)},
                {"cleaned", make_int(static_cast<std::int64_t>(sw.cleaned))},
                {"still-pending", make_int(static_cast<std::int64_t>(sw.still_pending))},
                {"skipped", make_int(static_cast<std::int64_t>(sw.skipped))},
                {"wait-us", make_int(static_cast<std::int64_t>(sw.wait_us))},
                {"schema", make_int(kLiteralXB)},
            };
            return build_orch_hash(kv);
        });
    // Issue #2588 AC1 + AC4: orch:scope-cancel-all — best-effort cancel
    // propagation across the scope's handles. Idempotent (request_cancel
    // is idempotent). Returns hash {ok, cancelled-count, schema=2588}.
    add("orch:scope-cancel-all", [&ev, build_orch_hash](std::span<const EvalValue> a) -> EvalValue {
        (void)orch_scheduler();
        auto* scope = aura::orch::find_agent_scope(static_cast<void*>(&ev));
        if (!scope) {
            return make_primitive_error(
                ev.string_heap_, ev.error_values_,
                "orch:scope-cancel-all: no scope (call orch:scope-spawn first)",
                ev.primitive_error_counter_ptr());
        }
        const auto before = scope->size();
        scope->cancel_all();
        aura::orch::g_orch_module_stats.scope_cancel_all_total.fetch_add(1,
                                                                         std::memory_order_relaxed);
        std::vector<std::pair<std::string, EvalValue>> kv = {
            {"ok", make_bool(true)},
            {"cancelled-count", make_int(static_cast<std::int64_t>(before))},
            {"schema", make_int(kLiteralPB)},
            {"schema-2083", make_int(kLiteralQB)},
            {"schema-schema-compat-k", make_int(kLiteralQB)},
            {"schema-2161", make_int(kLiteralRB)},
            {"schema-schema-compat-n", make_int(kLiteralRB)},
        };
        return build_orch_hash(kv);
    });
    // Issue #2926: orch:scope-resolve name [:include-descendants bool]
    // Session-local live find on the per-Evaluator AgentScope (no global
    // AgentRegistry). Best-effort against handles_ (+ optional children).
    // Missing name → ok=#f status=not-found (never hang). Issue #3598:
    // after the Done-path cleanup the slot is reclaimable-clean and find
    // retires it → not-found (the ghost no longer answers); a
    // done-but-not-yet-joined handle still resolves (the arena reservation
    // pins it). After scope slot dropped (empty session) → not-found.
    add("orch:scope-resolve",
        [&ev, build_orch_hash, orch_keyword_key, add_identity_plane,
         add_reclaimed_pending_lifecycle, add_body_not_run_lifecycle, parse_scope_addr_kw,
         resolve_scope_addr, make_scope_addr_fail](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty() || !types::is_string(a[0])) {
                return make_primitive_error(ev.string_heap_, ev.error_values_,
                                            "orch:scope-resolve: usage (orch:scope-resolve name "
                                            "[:include-descendants bool] [:path p])",
                                            ev.primitive_error_counter_ptr());
            }
            const auto name = heap_str_from(ev.string_heap_, a[0]);
            bool include_descendants = true;
            std::string addr_path;
            std::optional<std::int64_t> addr_child;
            for (std::size_t i = 1; i + 1 < a.size(); i += 2) {
                auto k = orch_keyword_key(a[i]);
                auto& val = a[i + 1];
                if (parse_scope_addr_kw(k, val, addr_path, addr_child)) {
                    continue;
                } else if ((k == "include-descendants" || k == "include_descendants") &&
                           types::is_bool(val)) {
                    include_descendants = types::as_bool(val);
                }
            }
            aura::orch::g_orch_module_stats.scope_resolve_total.fetch_add(
                1, std::memory_order_relaxed);
            auto* root = aura::orch::find_agent_scope(static_cast<void*>(&ev));
            aura::orch::AgentScope* scope = root;
            if (root && (!addr_path.empty() || addr_child.has_value())) {
                scope = resolve_scope_addr(*root, addr_path, addr_child);
                if (!scope) {
                    return make_scope_addr_fail(kLiteralYB, "invalid-path",
                                                "orch:scope-resolve: unknown :path / :child-index");
                }
            }
            aura::orch::AgentHandle* hp = scope ? scope->find(name, include_descendants) : nullptr;
            if (!hp) {
                aura::orch::g_orch_module_stats.scope_resolve_miss_total.fetch_add(
                    1, std::memory_order_relaxed);
                const auto sidx = ev.push_string_heap("not-found");
                const auto nidx = ev.push_string_heap(std::string(name));
                std::vector<std::pair<std::string, EvalValue>> kv = {
                    {"ok", make_bool(false)},
                    {"name", make_string(nidx)},
                    {"status", make_string(sidx)},
                    {"schema", make_int(kLiteralYB)},
                    {"schema-2926", make_int(kLiteralYB)},
                    {"schema-schema-compat-ad", make_int(kLiteralYB)},
                    {"schema-2751", make_int(aura::orch::kAgentDirectoryIssue)},
                    {"schema-aura-orch-k-agent-directory",
                     make_int(aura::orch::kAgentDirectoryIssue)},
                    {"schema-2588", make_int(kLiteralPB)},
                    {"schema-schema-compat-x", make_int(kLiteralPB)},
                    {"issue-2926", make_int(kLiteralYB)},
                    {"signature-schema-compat-l", make_int(kLiteralYB)},
                    {"scope-resolve-wired", make_int(1)},
                };
                // Issue #3216: scope-handle miss (production-only intern).
                add_identity_plane(kv, "scope-handle");
                return build_orch_hash(kv);
            }
            // Live status (same labels as directory_snapshot #2751).
            // Issue #3050: Reclaimed-but-not-done is "reclaimed" (not
            // "alive") so supervisors see per-handle status after
            // orch:scope-join-all (batch hash `status` is aggregate).
            const char* st = "unknown";
            if (!hp->ok) {
                st = "spawn-failed";
            } else if (!hp->fiber) {
                st = "unknown";
            } else if (hp->reclaimed_deferred_cleanup ||
                       (hp->fiber->is_reclaimed() && !hp->fiber->is_done())) {
                st = "reclaimed";
            } else if (hp->fiber->is_done()) {
                st = "done";
            } else if (hp->fiber->is_cancel_requested()) {
                st = "cancelled";
            } else {
                st = "alive";
            }
            const auto sidx = ev.push_string_heap(st);
            const auto nidx = ev.push_string_heap(hp->name.empty() ? std::string(name) : hp->name);
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"ok", make_bool(hp->ok)},
                {"id", make_int(static_cast<std::int64_t>(hp->id))},
                {"name", make_string(nidx)},
                {"status", make_string(sidx)},
                {"schema", make_int(kLiteralYB)},
                {"schema-2926", make_int(kLiteralYB)},
                {"schema-schema-compat-ad", make_int(kLiteralYB)},
                {"schema-2751", make_int(aura::orch::kAgentDirectoryIssue)},
                {"schema-aura-orch-k-agent-directory", make_int(aura::orch::kAgentDirectoryIssue)},
                {"schema-2588", make_int(kLiteralPB)},
                {"schema-schema-compat-x", make_int(kLiteralPB)},
                {"issue-2926", make_int(kLiteralYB)},
                {"signature-schema-compat-l", make_int(kLiteralYB)},
                {"scope-resolve-wired", make_int(1)},
                // Issue #3050: per-handle flags after mixed batch join
                // (authoritative vs orch:scope-join-all aggregate status).
                {"must-wait-reclaimed", make_bool(hp->must_wait_reclaimed)},
                {"reservation-held", make_bool(hp->reserved_memory_bytes != 0)},
                {"deferred-cleanup", make_bool(hp->reclaimed_deferred_cleanup)},
                // Issue #3527: same bool name as directory rows so the
                // three planes join on one key (no new query:*).
                {"reclaimed-deferred", make_bool(hp->reclaimed_deferred_cleanup)},
                {"schema-3050", make_int(kLiteralWB)},
                {"schema-cleanup-pending-count-wired-compat", make_int(kLiteralWB)},
                {"issue-3050", make_int(kLiteralWB)},
                {"signature-cleanup-pending-count-wired-compat", make_int(kLiteralWB)},
            };
            // Issue #3220: additive lifecycle while reservation still held.
            // Issue #4300: else share the directory/join body-not-run string
            // when the body try_acquire belt rejected (status stays as-is).
            if (hp->must_wait_reclaimed || hp->reclaimed_deferred_cleanup)
                add_reclaimed_pending_lifecycle(kv, true);
            else
                add_body_not_run_lifecycle(kv, hp->body_acquire_rejected());
            // Issue #3216: scope-handle plane (production-only intern).
            add_identity_plane(kv, "scope-handle");
            return build_orch_hash(kv);
        });
}
// Issue #5033: (orch:agent-directory) + (orch:agent-ask ...).
template <typename AddFn>
void RegSplitParts::register_agent_directory_primitives(Evaluator& ev, AddFn& add) {
    auto build_orch_hash =
        [&ev](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
        return RegSplitParts::build_orch_hash(ev, kv);
    };
    auto orch_keyword_key = [&ev](const EvalValue& v) -> std::string {
        return RegSplitParts::orch_keyword_key(ev, v);
    };
    auto add_deny_class = [&ev](std::vector<std::pair<std::string, EvalValue>>& kv,
                                aura::orch::AgentDenyClass cls, std::string_view detail,
                                std::uint64_t retry_ms, bool emit_retry) {
        RegSplitParts::add_deny_class(ev, kv, cls, detail, retry_ms, emit_retry);
    };
    auto add_identity_plane = [&ev](std::vector<std::pair<std::string, EvalValue>>& kv,
                                    const char* plane) {
        RegSplitParts::add_identity_plane(ev, kv, plane);
    };
    auto add_reclaimed_pending_lifecycle = [&ev](std::vector<std::pair<std::string, EvalValue>>& kv,
                                                 bool pending) {
        RegSplitParts::add_reclaimed_pending_lifecycle(ev, kv, pending);
    };
    // Issue #2751: orch:agent-directory — session-level Agent directory
    // surface (per-Evaluator AgentScope snapshot; NOT a process-global
    // registry). Optional filters:
    //   [:alive-only #t|#f]           (default #f)
    //   [:name-prefix "prefix"]       (default "")
    //   [:include-descendants #t|#f]  (default #t; hierarchy #2537)
    // Empty session (no scope-spawn yet) → ok=#t, agents=#(), count=0.
    // Soft / sandbox never denies. Snapshot is best-effort (AC2).
    // Returns hash {ok, agents, count, scopes-visited, schema=2751, …}.
    add("orch:agent-directory",
        [&ev, build_orch_hash, orch_keyword_key, add_identity_plane,
         add_reclaimed_pending_lifecycle](std::span<const EvalValue> a) -> EvalValue {
            aura::orch::AgentDirectoryFilter filter{};
            for (std::size_t i = 0; i + 1 < a.size(); i += 2) {
                auto k = orch_keyword_key(a[i]);
                auto& val = a[i + 1];
                if ((k == "alive-only" || k == "alive_only") && types::is_bool(val)) {
                    filter.alive_only = types::as_bool(val);
                } else if ((k == "include-descendants" || k == "include_descendants") &&
                           types::is_bool(val)) {
                    filter.include_descendants = types::as_bool(val);
                } else if ((k == "name-prefix" || k == "name_prefix") && types::is_string(val)) {
                    filter.name_prefix = heap_str_from(ev.string_heap_, val);
                }
            }
            aura::orch::AgentDirectorySnapshot snap;
            snap.schema = aura::orch::kAgentDirectoryIssue;
            auto* scope = aura::orch::find_agent_scope(static_cast<void*>(&ev));
            if (scope) {
                snap = scope->directory_snapshot(filter);
            }
            // Build agents vector of per-entry hashes.
            std::vector<EvalValue> agent_elems;
            agent_elems.reserve(snap.entries.size());
            for (const auto& e : snap.entries) {
                const auto nidx = ev.push_string_heap(e.name);
                const auto sidx = ev.push_string_heap(e.status);
                const auto pidx = ev.push_string_heap(e.scope_path);
                std::vector<std::pair<std::string, EvalValue>> ekv = {
                    {"name", make_string(nidx)},
                    {"id", make_int(static_cast<std::int64_t>(e.id))},
                    {"status", make_string(sidx)},
                    {"scope-path", make_string(pidx)},
                    {"ok", make_bool(e.ok)},
                    {"schema", make_int(aura::orch::kAgentDirectoryIssue)},
                    // Issue #3527: same keys as orch:scope-resolve so
                    // directory / scope-handle / name-table join. Bools
                    // intern nothing (Soft/Off zero extra string).
                    {"must-wait-reclaimed", make_bool(e.must_wait_reclaimed)},
                    {"reclaimed-deferred", make_bool(e.reclaimed_deferred)},
                };
                // Issue #3220 / #3251: additive lifecycle on directory rows.
                add_reclaimed_pending_lifecycle(ekv, e.lifecycle == "reclaimed-pending");
                if (e.lifecycle == "body-not-run" &&
                    aura::compiler::typed_audit::production_defaults_active()) {
                    auto lidx = ev.push_string_heap("body-not-run");
                    ekv.emplace_back("lifecycle", make_string(lidx));
                    (ekv.emplace_back("schema-3251", make_int(aura::orch::kAgentDenyClassIssue)),
                     ekv.emplace_back("schema-aura-orch-k-agent-deny-class",
                                      make_int(aura::orch::kAgentDenyClassIssue)));
                }
                agent_elems.push_back(build_orch_hash(ekv));
            }
            const auto vidx = ev.vector_heap_.size();
            ev.vector_heap_.emplace_back(agent_elems.begin(), agent_elems.end());
            aura::orch::g_orch_module_stats.agent_directory_total.fetch_add(
                1, std::memory_order_relaxed);
            aura::orch::g_orch_module_stats.agent_directory_entries_total.fetch_add(
                static_cast<std::uint64_t>(snap.entries.size()), std::memory_order_relaxed);
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"ok", make_bool(true)},
                {"agents", make_vector(vidx)},
                {"count", make_int(static_cast<std::int64_t>(snap.entries.size()))},
                {"scopes-visited", make_int(static_cast<std::int64_t>(snap.scopes_visited))},
                {"schema", make_int(aura::orch::kAgentDirectoryIssue)},
                {"schema-2751", make_int(aura::orch::kAgentDirectoryIssue)},
                {"schema-aura-orch-k-agent-directory", make_int(aura::orch::kAgentDirectoryIssue)},
                {"schema-2588", make_int(kLiteralPB)},
                {"schema-schema-compat-x", make_int(kLiteralPB)},
                {"schema-2537", make_int(aura::orch::kAgentScopeHierarchyIssue)},
                {"schema-aura-orch-k-agent-scope-hierarchy",
                 make_int(aura::orch::kAgentScopeHierarchyIssue)},
                {"schema-2083", make_int(kLiteralQB)},
                {"schema-schema-compat-k", make_int(kLiteralQB)},
                {"issue-2751", make_int(aura::orch::kAgentDirectoryIssue)},
                {"signature-aura-orch-k-agent-directory",
                 make_int(aura::orch::kAgentDirectoryIssue)},
                // Issue #3925: additive name-table occupancy (no new query:*).
                {"name-table-count", make_int(static_cast<std::int64_t>(
                                         ev.agent_names_ ? ev.agent_names_->size() : 0))},
            };
            // Issue #3216: directory plane (production-only intern).
            add_identity_plane(kv, "directory");
            return build_orch_hash(kv);
        });
    // Issue #2231 / #2538: orch:agent-ask name payload [:timeout-ms n] → hash
    // {ok, status, payload, correlation-id, schema-2231, schema-2538}.
    // Standard cross-agent request/response without a global registry
    // (#1966): C++ helper agent_ask builds a per-ask reply mailbox,
    // stamps MailKind::Ask + correlation_id (#2538 typed path) and
    // dual-writes the legacy "ask:<id>:<body>" prefix (#2231).
    add("orch:agent-ask",
        [&ev, build_orch_hash, add_deny_class,
         orch_keyword_key](std::span<const EvalValue> a) -> EvalValue {
            if (a.size() < 2 || !types::is_string(a[0])) {
                return make_primitive_error(
                    ev.string_heap_, ev.error_values_,
                    "orch:agent-ask: usage (orch:agent-ask name payload [:timeout-ms n])",
                    ev.primitive_error_counter_ptr());
            }
            auto name = heap_str_from(ev.string_heap_, a[0]);
            auto* hp = resolve_aura_agent(ev, name);
            if (!hp || !hp->ok) {
                return make_primitive_error(ev.string_heap_, ev.error_values_,
                                            "orch:agent-ask: unknown agent",
                                            ev.primitive_error_counter_ptr());
            }
            // Coerce payload to a string (mirror orch:agent-send).
            std::string payload;
            if (types::is_string(a[1]))
                payload = heap_str_from(ev.string_heap_, a[1]);
            else if (types::is_int(a[1]))
                payload = std::to_string(types::as_int(a[1]));
            else if (types::is_bool(a[1]))
                payload = types::as_bool(a[1]) ? "#t" : "#f";
            else
                payload = "payload";
            // Default timeout 5000ms. Issue #4732: the documented shape is
            // the :timeout-ms / :timeout_ms keyword; it used to be ignored
            // (every ask stalled for the 5000ms default) because only the
            // positional 3rd arg (int ms) was read. Both forms are honored,
            // and the keyword wins when both are present — same kw scan as
            // orch:agent-join / agent-recv / scope-join-all.
            std::uint64_t timeout_ms = kFiveThousand;
            if (a.size() >= 3 && types::is_int(a[2])) {
                const auto t = types::as_int(a[2]);
                if (t > 0)
                    timeout_ms = static_cast<std::uint64_t>(t);
            }
            for (std::size_t i = 2; i + 1 < a.size(); ++i) {
                if (!types::is_keyword(a[i]) && !types::is_symbol(a[i]))
                    continue;
                const auto k = orch_keyword_key(a[i]);
                if ((k == "timeout-ms" || k == "timeout_ms") && types::is_int(a[i + 1])) {
                    const auto t = types::as_int(a[i + 1]);
                    if (t > 0)
                        timeout_ms = static_cast<std::uint64_t>(t);
                }
            }
            // Delegate to the C++ helper (typed + dual-write legacy protocol).
            const auto r = aura::orch::agent_ask(*hp, payload, timeout_ms);
            // Encode the structured hash: ok / status / payload /
            // correlation-id / schema-2231 / schema-2538.
            auto st_s = r.status; // ok | timeout | backpressure | handoff-required | no-mailbox
                                  // | malformed
            auto st_idx = ev.push_string_heap(st_s);
            auto payload_idx = ev.push_string_heap(r.payload);
            auto corr_idx = ev.push_string_heap(std::to_string(r.correlation_id));
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"ok", make_bool(r.ok)},
                {"status", make_string(st_idx)},
                {"payload", make_string(payload_idx)},
                {"correlation-id", make_string(corr_idx)},
                {"schema", make_int(aura::orch::kAgentAskIssue)},
                {"schema-2231", make_int(aura::orch::kAgentAskIssue)},
                {"schema-aura-orch-k-agent-ask", make_int(aura::orch::kAgentAskIssue)},
                {"schema-2538", make_int(aura::orch::kAgentAskTypedCorrIssue)},
                {"schema-aura-orch-k-agent-ask-typed-corr",
                 make_int(aura::orch::kAgentAskTypedCorrIssue)},
            };
            // Issue #3940: Guard-live ask typed deny reuses recv-under-boundary.
            if (r.status == "recv-under-boundary")
                add_deny_class(kv, aura::orch::AgentDenyClass::Other, "recv-under-boundary", 0,
                               /*emit_retry=*/false);
            return build_orch_hash(kv);
        });
}
// Issue #5033: (orch:agent-reply ...).
template <typename AddFn>
void RegSplitParts::register_agent_reply_primitive(Evaluator& ev, AddFn& add) {
    auto build_orch_hash =
        [&ev](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
        return RegSplitParts::build_orch_hash(ev, kv);
    };
    auto add_deny_class = [&ev](std::vector<std::pair<std::string, EvalValue>>& kv,
                                aura::orch::AgentDenyClass cls, std::string_view detail,
                                std::uint64_t retry_ms, bool emit_retry) {
        RegSplitParts::add_deny_class(ev, kv, cls, detail, retry_ms, emit_retry);
    };
    // Issue #2401 / #2538: orch:agent-reply corr payload → hash
    // {ok, status, schema-2401, schema-2538}.
    // Standard worker-side response for orch:agent-ask. Corr is int or
    // string. Stamps MailKind::Reply + correlation_id (#2538) and
    // dual-writes reply:<id>: prefix. Looks up the pending-ask reply
    // mailbox (no AgentRegistry). Unknown corr / closed → structured
    // fail, no hang.
    add("orch:agent-reply",
        [&ev, build_orch_hash, add_deny_class](std::span<const EvalValue> a) -> EvalValue {
            if (a.size() < 2) {
                return make_primitive_error(
                    ev.string_heap_, ev.error_values_,
                    "orch:agent-reply: usage (orch:agent-reply corr payload)",
                    ev.primitive_error_counter_ptr());
            }
            std::uint64_t corr_id = 0;
            if (types::is_int(a[0])) {
                const auto v = types::as_int(a[0]);
                if (v < 0) {
                    return make_primitive_error(ev.string_heap_, ev.error_values_,
                                                "orch:agent-reply: corr must be non-negative",
                                                ev.primitive_error_counter_ptr());
                }
                corr_id = static_cast<std::uint64_t>(v);
            } else if (types::is_string(a[0])) {
                const auto s = heap_str_from(ev.string_heap_, a[0]);
                try {
                    corr_id = static_cast<std::uint64_t>(std::stoull(s));
                } catch (...) {
                    // [SILENCE-PRIM-#615] corr parse failure is a typed primitive error.
                    return make_primitive_error(ev.string_heap_, ev.error_values_,
                                                "orch:agent-reply: corr string not a number",
                                                ev.primitive_error_counter_ptr());
                }
            } else {
                return make_primitive_error(ev.string_heap_, ev.error_values_,
                                            "orch:agent-reply: corr must be int or string",
                                            ev.primitive_error_counter_ptr());
            }
            // Issue #4049: string / int / bool stay zero-cost (same short-circuit
            // as orch:agent-send). Packed (id . gen) with an in-bounds id
            // auto-runs stamp_stable_ref + handoff_ref, and the asker receives
            // the post-handoff stable-ref:id:gen body. Handoff failure returns
            // the existing structured status (handoff-required / export-stale)
            // and does NOT push.
            // Issue #4060: hash / vector / closure / a pair that is not that
            // packed shape are not a payload. Refuse on Soft and production
            // (message integrity, not a sandbox gate) — ok=#f,
            // status=unsupported-payload, no push. The string branch stays
            // first and does not grow a production check.
            std::string payload;
            std::optional<std::uint64_t> held_token;
            auto refuse_unsupported = [&]() -> EvalValue {
                aura::orch::g_orch_module_stats.agent_reply_fail_total.fetch_add(
                    1, std::memory_order_relaxed);
                auto sidx = ev.push_string_heap("unsupported-payload");
                std::vector<std::pair<std::string, EvalValue>> fkv = {
                    {"ok", make_bool(false)},
                    {"status", make_string(sidx)},
                    {"schema", make_int(aura::orch::kAgentReplyIssue)},
                    {"schema-2401", make_int(aura::orch::kAgentReplyIssue)},
                    {"schema-aura-orch-k-agent-reply", make_int(aura::orch::kAgentReplyIssue)},
                    {"schema-2231", make_int(aura::orch::kAgentAskIssue)},
                    {"schema-aura-orch-k-agent-ask", make_int(aura::orch::kAgentAskIssue)},
                    {"schema-2538", make_int(aura::orch::kAgentAskTypedCorrIssue)},
                    {"schema-aura-orch-k-agent-ask-typed-corr",
                     make_int(aura::orch::kAgentAskTypedCorrIssue)},
                    {"agent-reply-auto-handoff-wired", make_int(1)},
                };
                return build_orch_hash(fkv);
            };
            if (types::is_string(a[1])) {
                payload = heap_str_from(ev.string_heap_, a[1]);
            } else if (types::is_int(a[1])) {
                payload = std::to_string(types::as_int(a[1]));
            } else if (types::is_bool(a[1])) {
                payload = types::as_bool(a[1]) ? "#t" : "#f";
            } else if (types::is_pair(a[1]) && ev.workspace_flat_) {
                // Issue #2848 AC1 shape: packed StableNodeRef (id . gen).
                // Require in-bounds id so ordinary cons lists of ints do not
                // spuriously enter the handoff path.
                const auto outer = types::as_pair_idx(a[1]);
                bool is_stable_shape = false;
                aura::ast::FlatAST::StableNodeRef held{};
                if (outer < ev.pairs_.size() &&
                    types::is_int(ev.pairs_.load_car(PairSlotId::from_size(outer)))) {
                    held.id = static_cast<aura::ast::NodeId>(
                        types::as_int(ev.pairs_.load_car(PairSlotId::from_size(outer))));
                    const auto cdr = ev.pairs_.load_cdr(PairSlotId::from_size(outer));
                    if (types::is_pair(cdr)) {
                        const auto inner = types::as_pair_idx(cdr);
                        if (inner < ev.pairs_.size() &&
                            types::is_int(ev.pairs_.load_car(PairSlotId::from_size(inner)))) {
                            held.gen = static_cast<std::uint16_t>(
                                types::as_int(ev.pairs_.load_car(PairSlotId::from_size(inner))));
                            is_stable_shape = true;
                        }
                    } else if (types::is_int(cdr)) {
                        held.gen = static_cast<std::uint16_t>(types::as_int(cdr));
                        is_stable_shape = true;
                    }
                }
                auto* ws = ev.workspace_flat_;
                if (is_stable_shape && held.id != aura::ast::NULL_NODE && held.id < ws->size()) {
                    // Soft / production: prefer export path for consistency (AC6).
                    ev.stamp_stable_ref(held);
                    auto out = ev.handoff_ref(std::move(held));
                    if (!out) {
                        // Structured typed failure — not a silent "payload" body.
                        aura::orch::g_orch_module_stats.agent_send_handoff_fail_total.fetch_add(
                            1, std::memory_order_relaxed);
                        const char* fail_st = "handoff-required";
                        if (!ev.last_mutate_error().empty() &&
                            ev.last_mutate_error().find("stale") != std::string::npos)
                            fail_st = "export-stale";
                        auto sidx = ev.push_string_heap(fail_st);
                        std::vector<std::pair<std::string, EvalValue>> fkv = {
                            {"ok", make_bool(false)},
                            {"status", make_string(sidx)},
                            {"schema", make_int(aura::orch::kAgentReplyIssue)},
                            {"schema-2401", make_int(aura::orch::kAgentReplyIssue)},
                            {"schema-aura-orch-k-agent-reply",
                             make_int(aura::orch::kAgentReplyIssue)},
                            {"schema-2231", make_int(aura::orch::kAgentAskIssue)},
                            {"schema-aura-orch-k-agent-ask", make_int(aura::orch::kAgentAskIssue)},
                            {"schema-2538", make_int(aura::orch::kAgentAskTypedCorrIssue)},
                            {"schema-aura-orch-k-agent-ask-typed-corr",
                             make_int(aura::orch::kAgentAskTypedCorrIssue)},
                            {"agent-reply-auto-handoff-wired", make_int(1)},
                        };
                        add_deny_class(fkv, aura::orch::AgentDenyClass::Handoff, fail_st, 0,
                                       /*emit_retry=*/false);
                        return build_orch_hash(fkv);
                    }
                    held_token = static_cast<std::uint64_t>(out->id);
                    // Encode post-handoff id:gen so the asker can rehydrate.
                    payload =
                        "stable-ref:" + std::to_string(out->id) + ":" + std::to_string(out->gen);
                } else {
                    // Issue #4060: ordinary list / non-stable pair. Do not
                    // coerce to the literal "payload" and do not push.
                    return refuse_unsupported();
                }
            } else {
                // Issue #4060: hash, vector, closure, and any other non-scalar.
                return refuse_unsupported();
            }
            // Issue #4049: resolve the replying agent's handle (the current
            // fiber's name-table / scope handle when one is bound) so BP notes
            // that handle's bp_scope_id and the producer-throttle arm can run —
            // reply is a second send, not a process-bucket event. Unbound host
            // fiber: reply_from stays null and agent_reply routes empty-scope
            // production events to the overflow gauge.
            aura::orch::AgentHandle* reply_from = nullptr;
            if (auto* f = aura::serve::g_current_fiber) {
                if (ev.agent_names_) {
                    if (auto* h = ev.agent_names_->find_by_fiber(f->id()))
                        reply_from = h;
                }
                if (!reply_from) {
                    if (auto* scope = aura::orch::find_agent_scope(static_cast<void*>(&ev))) {
                        if (auto* h = scope->find_by_fiber(f->id()))
                            reply_from = h;
                    }
                }
            }
            const auto r = aura::orch::agent_reply(corr_id, payload, /*reply_dest=*/nullptr,
                                                   reply_from, held_token);
            auto st_idx = ev.push_string_heap(r.status);
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"ok", make_bool(r.ok)},
                {"status", make_string(st_idx)},
                {"schema", make_int(aura::orch::kAgentReplyIssue)},
                {"schema-2401", make_int(aura::orch::kAgentReplyIssue)},
                {"schema-aura-orch-k-agent-reply", make_int(aura::orch::kAgentReplyIssue)},
                {"schema-2231", make_int(aura::orch::kAgentAskIssue)},
                {"schema-aura-orch-k-agent-ask", make_int(aura::orch::kAgentAskIssue)},
                {"schema-2538", make_int(aura::orch::kAgentAskTypedCorrIssue)},
                {"schema-aura-orch-k-agent-ask-typed-corr",
                 make_int(aura::orch::kAgentAskTypedCorrIssue)},
                {"agent-reply-auto-handoff-wired", make_int(1)},
            };
            return build_orch_hash(kv);
        });
}
// Issue #5033: (orch:agent-send ...).
template <typename AddFn>
void RegSplitParts::register_agent_send_primitive(Evaluator& ev, AddFn& add) {
    auto build_orch_hash =
        [&ev](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
        return RegSplitParts::build_orch_hash(ev, kv);
    };
    auto add_deny_class = [&ev](std::vector<std::pair<std::string, EvalValue>>& kv,
                                aura::orch::AgentDenyClass cls, std::string_view detail,
                                std::uint64_t retry_ms, bool emit_retry) {
        RegSplitParts::add_deny_class(ev, kv, cls, detail, retry_ms, emit_retry);
    };
    // Issue #2011: language surface for agent_send / agent_recv.
    // Issue #3442: resolve_aura_agent (name-table then session-local
    // AgentScope::find) so orch:scope-spawn agents are on this plane.
    // Issue #2848: StableNodeRef-bearing payloads (query :stable-ref pair shape
    // (id . gen) / (id . (gen . _))) auto-run Evaluator::handoff_ref then
    // stamp held_ref_token + handoff_completed before push. Ordinary
    // string/int/bool remain zero-cost (no held_ref_token). Handoff failure
    // returns structured status "handoff-required" / "export-stale" — never
    // ambiguous Closed conflation with mailbox-closed. Soft / sandbox=off
    // still prefer the export path for consistency (AC6). #2663 gate stays
    // hard for raw C++ MultiFiberMailbox::push callers (defense in depth).
    add("orch:agent-send",
        [&ev, build_orch_hash, add_deny_class](std::span<const EvalValue> a) -> EvalValue {
            if (a.size() < 2 || !types::is_string(a[0])) {
                return make_primitive_error(ev.string_heap_, ev.error_values_,
                                            "orch:agent-send: usage (orch:agent-send name payload)",
                                            ev.primitive_error_counter_ptr());
            }
            auto name = heap_str_from(ev.string_heap_, a[0]);
            auto* hp = resolve_aura_agent(ev, name);
            if (!hp || !hp->ok) {
                return make_primitive_error(ev.string_heap_, ev.error_values_,
                                            "orch:agent-send: unknown agent",
                                            ev.primitive_error_counter_ptr());
            }
            aura::serve::mf_mailbox::MailMessage msg;
            msg.priority = aura::serve::mf_mailbox::MailPriority::Normal;
            bool auto_handoff_ok = false;
            // AC2: string/int/bool — existing short-circuit; no held_ref_token,
            // no handoff work, single optional load on the #2663 gate.
            // Issue #4060: anything else that is not a packed in-bounds
            // StableNodeRef returns ok=#f status=unsupported-payload and
            // does not push. Soft and production share this refuse (integrity,
            // not a sandbox gate). Reuses send_closed_total — the existing
            // non-Ok counter — because agent_send is not called.
            auto refuse_unsupported = [&]() -> EvalValue {
                aura::orch::g_orch_module_stats.send_closed_total.fetch_add(
                    1, std::memory_order_relaxed);
                auto sidx = ev.push_string_heap("unsupported-payload");
                std::vector<std::pair<std::string, EvalValue>> fkv = {
                    {"ok", make_bool(false)},
                    {"status", make_string(sidx)},
                    {"schema", make_int(kLiteralFB)},
                    {"schema-2011", make_int(kLiteralGB)},
                    {"schema-schema-compat-f", make_int(kLiteralGB)},
                    {"schema-2848", make_int(aura::orch::kAgentSendAutoHandoffIssue)},
                    {"schema-aura-orch-k-agent-send-auto-handoff",
                     make_int(aura::orch::kAgentSendAutoHandoffIssue)},
                    {"agent-send-auto-handoff-wired", make_int(1)},
                };
                return build_orch_hash(fkv);
            };
            if (types::is_string(a[1])) {
                msg.payload = heap_str_from(ev.string_heap_, a[1]);
            } else if (types::is_int(a[1])) {
                msg.payload = std::to_string(types::as_int(a[1]));
            } else if (types::is_bool(a[1])) {
                msg.payload = types::as_bool(a[1]) ? "#t" : "#f";
            } else if (types::is_pair(a[1]) && ev.workspace_flat_) {
                // Issue #2848 AC1: packed StableNodeRef (id . gen) shape.
                // Require in-bounds id so ordinary cons lists of ints do not
                // spuriously enter the handoff path.
                const auto outer = types::as_pair_idx(a[1]);
                bool is_stable_shape = false;
                aura::ast::FlatAST::StableNodeRef held{};
                if (outer < ev.pairs_.size() &&
                    types::is_int(ev.pairs_.load_car(PairSlotId::from_size(outer)))) {
                    held.id = static_cast<aura::ast::NodeId>(
                        types::as_int(ev.pairs_.load_car(PairSlotId::from_size(outer))));
                    const auto cdr = ev.pairs_.load_cdr(PairSlotId::from_size(outer));
                    if (types::is_pair(cdr)) {
                        const auto inner = types::as_pair_idx(cdr);
                        if (inner < ev.pairs_.size() &&
                            types::is_int(ev.pairs_.load_car(PairSlotId::from_size(inner)))) {
                            held.gen = static_cast<std::uint16_t>(
                                types::as_int(ev.pairs_.load_car(PairSlotId::from_size(inner))));
                            is_stable_shape = true;
                        }
                    } else if (types::is_int(cdr)) {
                        held.gen = static_cast<std::uint16_t>(types::as_int(cdr));
                        is_stable_shape = true;
                    }
                }
                auto* ws = ev.workspace_flat_;
                if (is_stable_shape && held.id != aura::ast::NULL_NODE && held.id < ws->size()) {
                    // Soft / production: prefer export path for consistency (AC6).
                    ev.stamp_stable_ref(held);
                    auto out = ev.handoff_ref(std::move(held));
                    if (!out) {
                        // Structured typed failure — not silent Closed (#2848 AC1).
                        aura::orch::g_orch_module_stats.agent_send_handoff_fail_total.fetch_add(
                            1, std::memory_order_relaxed);
                        // Distinguish export-stale vs generic handoff-required when
                        // last_mutate_error_ carries a stale-ref reason.
                        const char* fail_st = "handoff-required";
                        if (!ev.last_mutate_error().empty() &&
                            ev.last_mutate_error().find("stale") != std::string::npos)
                            fail_st = "export-stale";
                        auto sidx = ev.push_string_heap(fail_st);
                        std::vector<std::pair<std::string, EvalValue>> fkv = {
                            {"ok", make_bool(false)},
                            {"status", make_string(sidx)},
                            {"schema", make_int(aura::orch::kAgentSendAutoHandoffIssue)},
                            {"schema-2848", make_int(aura::orch::kAgentSendAutoHandoffIssue)},
                            {"schema-aura-orch-k-agent-send-auto-handoff",
                             make_int(aura::orch::kAgentSendAutoHandoffIssue)},
                            {"schema-2011", make_int(kLiteralGB)},
                            {"schema-schema-compat-f", make_int(kLiteralGB)},
                            {"schema-2663", make_int(kLiteralZB)},
                            {"schema-schema-compat-y", make_int(kLiteralZB)},
                            {"agent-send-auto-handoff-wired", make_int(1)},
                        };
                        add_deny_class(fkv, aura::orch::AgentDenyClass::Handoff, fail_st, 0,
                                       /*emit_retry=*/false);
                        return build_orch_hash(fkv);
                    }
                    aura::orch::stamp_mail_message_handoff_completed(
                        msg, static_cast<std::uint64_t>(out->id));
                    // Encode post-handoff id:gen so receivers can rehydrate.
                    msg.payload =
                        "stable-ref:" + std::to_string(out->id) + ":" + std::to_string(out->gen);
                    auto_handoff_ok = true;
                    aura::orch::g_orch_module_stats.agent_send_auto_handoff_total.fetch_add(
                        1, std::memory_order_relaxed);
                } else {
                    // Issue #4060: ordinary list / non-stable pair.
                    return refuse_unsupported();
                }
            } else {
                // Issue #4060: hash, vector, closure, and any other non-scalar.
                return refuse_unsupported();
            }
            auto st = aura::orch::agent_send(*hp, std::move(msg)); // orch-raw-send-ok
            const char* st_s = "ok";
            aura::orch::AgentDenyClass send_deny = aura::orch::AgentDenyClass::None;
            if (st == aura::serve::mf_mailbox::PushStatus::Backpressure)
                st_s = "backpressure";
            else if (st == aura::serve::mf_mailbox::PushStatus::Closed) {
                st_s = "closed";
                send_deny = aura::orch::AgentDenyClass::Closed;
            } else if (st == aura::serve::mf_mailbox::PushStatus::HandoffRequired) {
                st_s = "handoff-required";
                send_deny = aura::orch::AgentDenyClass::Handoff;
            }
            auto sidx = ev.push_string_heap(st_s);
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"ok", make_bool(st == aura::serve::mf_mailbox::PushStatus::Ok)},
                {"status", make_string(sidx)},
                {"schema", make_int(kLiteralFB)},
                {"schema-2011", make_int(kLiteralGB)},
                {"schema-schema-compat-f", make_int(kLiteralGB)},
                {"schema-2848", make_int(aura::orch::kAgentSendAutoHandoffIssue)},
                {"schema-aura-orch-k-agent-send-auto-handoff",
                 make_int(aura::orch::kAgentSendAutoHandoffIssue)},
                {"agent-send-auto-handoff-wired", make_int(1)},
            };
            if (auto_handoff_ok)
                kv.push_back({"auto-handoff", make_bool(true)});
            add_deny_class(kv, send_deny, st_s, 0, /*emit_retry=*/false);
            return build_orch_hash(kv);
        });
}
// Issue #5033: (orch:agent-recv / agent-touch / agent-poll).
template <typename AddFn>
void RegSplitParts::register_agent_recv_primitives(Evaluator& ev, AddFn& add) {
    auto build_orch_hash =
        [&ev](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
        return RegSplitParts::build_orch_hash(ev, kv);
    };
    auto orch_keyword_key = [&ev](const EvalValue& v) -> std::string {
        return RegSplitParts::orch_keyword_key(ev, v);
    };
    auto add_deny_class = [&ev](std::vector<std::pair<std::string, EvalValue>>& kv,
                                aura::orch::AgentDenyClass cls, std::string_view detail,
                                std::uint64_t retry_ms, bool emit_retry) {
        RegSplitParts::add_deny_class(ev, kv, cls, detail, retry_ms, emit_retry);
    };
    add("orch:agent-recv",
        [&ev, build_orch_hash, orch_keyword_key,
         add_deny_class](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty() || !types::is_string(a[0])) {
                return make_primitive_error(ev.string_heap_, ev.error_values_,
                                            "orch:agent-recv: usage (orch:agent-recv name "
                                            "[:wait bool] [:timeout-ms n])",
                                            ev.primitive_error_counter_ptr());
            }
            auto name = heap_str_from(ev.string_heap_, a[0]);
            auto* hp = resolve_aura_agent(ev, name);
            if (!hp || !hp->ok) {
                return make_primitive_error(ev.string_heap_, ev.error_values_,
                                            "orch:agent-recv: unknown agent",
                                            ev.primitive_error_counter_ptr());
            }
            bool wait = true;
            int timeout_ms = -1;
            for (std::size_t i = 1; i + 1 < a.size(); i += 2) {
                auto k = orch_keyword_key(a[i]);
                if ((k == "wait") && types::is_bool(a[i + 1])) {
                    wait = types::as_bool(a[i + 1]);
                } else if ((k == "timeout-ms" || k == "timeout_ms") && types::is_int(a[i + 1])) {
                    timeout_ms =
                        static_cast<int>(std::max<std::int64_t>(0, types::as_int(a[i + 1])));
                }
            }
            if (!wait && timeout_ms < 0)
                timeout_ms = 0;
            // Issue #4873: the agent body holds the per-Evaluator apply gate
            // for its whole lifetime, so a blocking recv inside it used to
            // keep a sibling agent's body from starting until this wait
            // expired (agent-ask to that sibling then timed out). Release
            // the gate across the wait; reacquire (yielding) before the body
            // touches evaluator state again.
            const auto gate_identity = aura::orch::orch_current_fiber_id();
            const bool gate_paused =
                (wait && timeout_ms != 0) && ev.pause_agent_apply_for_wait(gate_identity);
            auto rec = aura::orch::agent_recv_result(*hp, wait, timeout_ms);
            if (gate_paused) {
                while (!ev.try_resume_agent_apply_after_wait(gate_identity))
                    agent_apply_gate_retry();
            }
            auto msg = rec.message;
            // Issue #4026: import_proxy recv is typed deny Soft+prod (ownership
            // dual-consumer). empty=#f so hosts do not busy-loop; distinct
            // from quiet empty. send/ask/reply on proxy stay allowed.
            if (std::string_view(rec.status) == "recv-proxy-denied" ||
                (!msg && hp->last_recv_proxy_denied)) {
                hp->last_recv_proxy_denied = false; // consumed once
                auto sidx = ev.push_string_heap("recv-proxy-denied");
                auto pidx = ev.push_string_heap("");
                std::vector<std::pair<std::string, EvalValue>> kv = {
                    {"ok", make_bool(false)},
                    {"empty", make_bool(false)},
                    {"status", make_string(sidx)},
                    {"payload", make_string(pidx)},
                    {"schema", make_int(kLiteralFB)},
                    {"schema-2011", make_int(kLiteralGB)},
                    {"schema-schema-compat-f", make_int(kLiteralGB)},
                    {"schema-4026", make_int(aura::orch::kRecvProxyDeniedIssue)},
                    {"schema-aura-orch-k-recv-proxy-denied",
                     make_int(aura::orch::kRecvProxyDeniedIssue)},
                    {"issue-4026", make_int(aura::orch::kRecvProxyDeniedIssue)},
                    {"signature-aura-orch-k-recv-proxy-denied",
                     make_int(aura::orch::kRecvProxyDeniedIssue)},
                };
                add_deny_class(kv, aura::orch::AgentDenyClass::Other, "recv-proxy-denied", 0,
                               /*emit_retry=*/false);
                return build_orch_hash(kv);
            }
            // Issue #3565 + #3642: production unstamped/stale held_ref after
            // steal is not a successful payload (mailbox cleared the stale
            // stable-ref string; #3642 consumes stale as nullopt at the
            // mailbox and rides the handle flag). Typed handoff-required,
            // reuse send-side deny-class. Soft delivers as today.
            // Issue #4001: RecvResult.status is the C++ SSOT; flag fallback
            // stays so a leftover handle peek still matches.
            const bool stale_handoff_surface =
                (std::string_view(rec.status) == "handoff-required") ||
                (msg && msg->held_ref_token.has_value() && !msg->handoff_completed &&
                 aura::compiler::typed_audit::production_defaults_active()) ||
                (!msg && hp->last_recv_stale_handoff &&
                 aura::compiler::typed_audit::production_defaults_active());
            if (stale_handoff_surface) {
                hp->last_recv_stale_handoff = false; // consumed once
                auto sidx = ev.push_string_heap("handoff-required");
                auto pidx = ev.push_string_heap("");
                std::vector<std::pair<std::string, EvalValue>> kv = {
                    {"ok", make_bool(false)},
                    {"empty", make_bool(false)},
                    {"status", make_string(sidx)},
                    {"payload", make_string(pidx)},
                    {"schema", make_int(kLiteralFB)},
                    {"schema-2011", make_int(kLiteralGB)},
                    {"schema-schema-compat-f", make_int(kLiteralGB)},
                    {"schema-2848", make_int(aura::orch::kAgentSendAutoHandoffIssue)},
                    {"schema-aura-orch-k-agent-send-auto-handoff",
                     make_int(aura::orch::kAgentSendAutoHandoffIssue)},
                    {"schema-3565", make_int(aura::orch::kRecvHeldRefAfterStealIssue)},
                    {"schema-aura-orch-k-recv-held-ref-after-steal",
                     make_int(aura::orch::kRecvHeldRefAfterStealIssue)},
                    {"issue-3565", make_int(aura::orch::kRecvHeldRefAfterStealIssue)},
                    {"signature-aura-orch-k-recv-held-ref-after-steal",
                     make_int(aura::orch::kRecvHeldRefAfterStealIssue)},
                };
                add_deny_class(kv, aura::orch::AgentDenyClass::Handoff, "handoff-required", 0,
                               /*emit_retry=*/false);
                return build_orch_hash(kv);
            }
            // Issue #3673: Guard-live Policy A reject is not a quiet empty —
            // typed deny (deny-class=other / deny-detail=recv-under-boundary,
            // #3251 intern, emit_retry=#t) so Agents can branch instead of
            // busy-looping (#2347). Policy A stays (no park); the mailbox
            // bumped its soft/hard counters per face as before. Soft / Off:
            // falls through to empty=#t unchanged (zero extra intern).
            if (std::string_view(rec.status) == "recv-under-boundary" ||
                (!msg && hp->last_recv_boundary_reject &&
                 aura::compiler::typed_audit::production_defaults_active())) {
                hp->last_recv_boundary_reject = false; // consumed once
                auto sidx = ev.push_string_heap("recv-under-boundary");
                auto pidx = ev.push_string_heap("");
                std::vector<std::pair<std::string, EvalValue>> kv = {
                    {"ok", make_bool(false)},
                    {"empty", make_bool(false)},
                    {"status", make_string(sidx)},
                    {"payload", make_string(pidx)},
                    {"schema", make_int(kLiteralFB)},
                    {"schema-2011", make_int(kLiteralGB)},
                    {"schema-schema-compat-f", make_int(kLiteralGB)},
                    {"schema-2188", make_int(kLiteralAC)},
                    {"schema-schema-compat-q", make_int(kLiteralAC)},
                    {"schema-2347", make_int(kLiteralBC)},
                    {"schema-schema-compat-t", make_int(kLiteralBC)},
                };
                add_deny_class(kv, aura::orch::AgentDenyClass::Other, "recv-under-boundary", 0,
                               /*emit_retry=*/true);
                return build_orch_hash(kv);
            }
            if (!msg) {
                std::vector<std::pair<std::string, EvalValue>> kv = {
                    {"ok", make_bool(false)},
                    {"empty", make_bool(true)},
                    {"payload",
                     [&] {
                         auto s = ev.push_string_heap("");
                         return make_string(s);
                     }()},
                    {"schema", make_int(kLiteralFB)},
                    {"schema-2011", make_int(kLiteralGB)},
                    {"schema-schema-compat-f", make_int(kLiteralGB)},
                };
                return build_orch_hash(kv);
            }
            auto pidx = ev.push_string_heap(msg->payload);
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"ok", make_bool(true)},
                {"empty", make_bool(false)},
                {"payload", make_string(pidx)},
                {"schema", make_int(kLiteralFB)},
                {"schema-2011", make_int(kLiteralGB)},
                {"schema-schema-compat-f", make_int(kLiteralGB)},
            };
            // Issue #4722: the delivered request carried no usable correlation
            // handle — a responder had to parse the legacy "ask:<id>:<body>"
            // payload prefix by hand (the repro's string-ref loop) and the
            // #2538 typed id that agent_ask already stamped on the MailMessage
            // was dropped here. Expose it as a real key, plus the mail kind so
            // a responder can tell an ask from a reply/normal message.
            // The payload prefix stays dual-written (agent_ask /
            // agent_reply still format it) for #2231/#2401 compatibility:
            // existing responders that parse it keep working; new ones should
            // read correlation-id.
            if (msg->correlation_id != 0)
                kv.push_back(
                    {"correlation-id", make_int(static_cast<std::int64_t>(msg->correlation_id))});
            const char* mail_kind_name = "normal";
            if (msg->kind == aura::serve::mf_mailbox::MailKind::Ask)
                mail_kind_name = "ask";
            else if (msg->kind == aura::serve::mf_mailbox::MailKind::Reply)
                mail_kind_name = "reply";
            kv.push_back({"kind", make_string(ev.push_string_heap(mail_kind_name))});
            return build_orch_hash(kv);
        });
    // Issue #2080: explicit progress touch for ProgressClock mode agents
    // (attach_mailbox=#f + keepalive_interval_ms > 0). Updates the shared
    // last_keepalive_us clock so watch_agent_liveness can distinguish Alive
    // vs Stalled. No-op for MailboxKeepalive (host helper owns the clock)
    // or Off (no liveness). Issue #2540: also a recommended coop poll edge.
    add("orch:agent-touch", [&ev, build_orch_hash](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty() || !types::is_string(a[0])) {
            return make_primitive_error(ev.string_heap_, ev.error_values_,
                                        "orch:agent-touch: usage (orch:agent-touch name)",
                                        ev.primitive_error_counter_ptr());
        }
        auto name = heap_str_from(ev.string_heap_, a[0]);
        // Issue #3727: name-table miss → session-local AgentScope::find
        // (same resolve as send/recv/ask/join). Soft/Off: pointer walk.
        auto* hp = resolve_aura_agent(ev, name);
        if (!hp || !hp->ok) {
            return make_primitive_error(ev.string_heap_, ev.error_values_,
                                        "orch:agent-touch: unknown agent",
                                        ev.primitive_error_counter_ptr());
        }
        aura::orch::note_agent_progress(*hp);
        std::vector<std::pair<std::string, EvalValue>> kv = {
            {"ok", make_bool(true)},
            {"schema", make_int(kLiteralFB)},
            {"schema-2008", make_int(kLiteralCC)},
            {"schema-schema-compat-e", make_int(kLiteralCC)},
            {"schema-2080", make_int(kLiteralDC)},
            {"schema-schema-compat-i", make_int(kLiteralDC)},
            {"schema-2540", make_int(aura::orch::kAgentMaxNoYieldIssue)},
            {"schema-aura-orch-k-agent-max-no-yield", make_int(aura::orch::kAgentMaxNoYieldIssue)},
        };
        return build_orch_hash(kv);
    });
    // Issue #2540: cooperative yield poll for long-running agent bodies.
    // (orch:agent-poll name) → hash {ok, yielded, schema-2540}.
    // Forces Fiber::yield when max_no_yield_ms window elapsed; no-op when 0.
    add("orch:agent-poll", [&ev, build_orch_hash](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty() || !types::is_string(a[0])) {
            return make_primitive_error(ev.string_heap_, ev.error_values_,
                                        "orch:agent-poll: usage (orch:agent-poll name)",
                                        ev.primitive_error_counter_ptr());
        }
        auto name = heap_str_from(ev.string_heap_, a[0]);
        // Issue #3727: name-table miss → session-local AgentScope::find.
        auto* hp = resolve_aura_agent(ev, name);
        if (!hp || !hp->ok) {
            return make_primitive_error(ev.string_heap_, ev.error_values_,
                                        "orch:agent-poll: unknown agent",
                                        ev.primitive_error_counter_ptr());
        }
        const bool yielded = aura::orch::agent_poll(*hp);
        std::vector<std::pair<std::string, EvalValue>> kv = {
            {"ok", make_bool(true)},
            {"yielded", make_bool(yielded)},
            {"schema", make_int(aura::orch::kAgentMaxNoYieldIssue)},
            {"schema-2540", make_int(aura::orch::kAgentMaxNoYieldIssue)},
            {"schema-aura-orch-k-agent-max-no-yield", make_int(aura::orch::kAgentMaxNoYieldIssue)},
        };
        return build_orch_hash(kv);
    });
}
// Issue #5033: (orch:parallel-intend) alias + (orch:compose-workflow).
template <typename AddFn>
void RegSplitParts::register_orch_workflow_primitives(Evaluator& ev, AddFn& add) {
    auto build_orch_hash =
        [&ev](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
        return RegSplitParts::build_orch_hash(ev, kv);
    };
    auto orch_keyword_key = [&ev](const EvalValue& v) -> std::string {
        return RegSplitParts::orch_keyword_key(ev, v);
    };
    // Issue #2852: supervised-batch / workflow-apply sugar. Maps a composed
    // WorkflowFailurePolicy onto parallel_intend (Phase A) + scope.watch_all
    // (Phase B, optional) + residual observation (Phase C). Hosts stay in
    // control of fibers / agents / reclaim (#2661) — no AgentRegistry.
    //   (orch:supervise-batch tasks policy [:stall-timeout-ms n]
    //                                   [:watch-scope bool]
    //                                   [:region-keys vec])
    //     → hash {ok, ok-count, err-count, status, residual-observed,
    //             schema-2852}
    // Issue #4000: optional :region-keys (same vector as parallel-intend)
    // forwards into TaskSpec / AgentSpec. Missing → region_key=0 Serialized.
    // Do not auto-invent keys.
    // Soft / sandbox=off never hard-denies beyond the existing watch_all /
    // parallel_intend gates (AC6). Defaults FailurePolicy surfaces
    // unchanged for non-callers (AC1).
    // Issue #2843: orch:compose-workflow — Aura surface for #2756
    // WorkflowFailurePolicy composition. Returns a structured hash that
    // projects onto parallel-intend kwargs + orch:scope-watch kwargs
    // (and may be passed as :workflow hash to either prim). Soft never
    // hard-denies. Unused path leaves #2007/#2229/#2539/#2756 defaults.
    //
    //   (orch:compose-workflow batch-policy
    //      [:residual 'report|'cancel|'defer]
    //      [:max-retries n] [:consecutive-fail-limit n] [:retry-backoff-ms n])
    //   → hash {ok, batch-policy, failure-policy, agent/policy, residual,
    //           max-retries, …, schema-2756, schema-2843}
    add("orch:compose-workflow",
        [&ev, build_orch_hash, orch_keyword_key](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty()) {
                return make_primitive_error(
                    ev.string_heap_, ev.error_values_,
                    "orch:compose-workflow: usage "
                    "(orch:compose-workflow batch-policy [:residual r] "
                    "[:max-retries n] [:consecutive-fail-limit n] [:retry-backoff-ms n])",
                    ev.primitive_error_counter_ptr());
            }
            using FP = aura::serve::parallel_orch::FailurePolicy;
            FP batch = FP::CollectAll;
            auto parse_batch = [](std::string_view v) -> FP {
                while (!v.empty() && v[0] == ':')
                    v = v.substr(1);
                if (v == "fail-fast" || v == "fail_fast")
                    return FP::FailFast;
                if (v == "collect-all" || v == "collect_all")
                    return FP::CollectAll;
                if (v == "retry-n" || v == "retry_n" || v == "retry")
                    return FP::RetryN;
                if (v == "circuit-breaker" || v == "circuit_breaker" || v == "circuit")
                    return FP::CircuitBreaker;
                return FP::CollectAll;
            };
            if (types::is_string(a[0]) || types::is_keyword(a[0]) || types::is_symbol(a[0])) {
                std::string v = orch_keyword_key(a[0]);
                batch = parse_batch(v);
            } else if (types::is_int(a[0])) {
                const auto n = types::as_int(a[0]);
                if (n == 0)
                    batch = FP::FailFast;
                else if (n == 1)
                    batch = FP::CollectAll;
                else if (n == 2)
                    batch = FP::RetryN;
                else if (n == 3)
                    batch = FP::CircuitBreaker;
            }
            auto residual = aura::orch::ResidualReclaimPreference::Report;
            std::uint32_t max_retries = 0;
            std::uint32_t consecutive_fail_limit = 3;
            std::uint32_t retry_backoff_ms = 0;
            for (std::size_t i = 1; i + 1 < a.size(); i += 2) {
                auto k = orch_keyword_key(a[i]);
                auto& val = a[i + 1];
                if (k == "residual" &&
                    (types::is_string(val) || types::is_keyword(val) || types::is_symbol(val))) {
                    std::string rv = types::is_string(val) ? heap_str_from(ev.string_heap_, val)
                                                           : orch_keyword_key(val);
                    while (!rv.empty() && rv[0] == ':')
                        rv = rv.substr(1);
                    if (rv == "cancel" || rv == "cancel-on-residual")
                        residual = aura::orch::ResidualReclaimPreference::Cancel;
                    else if (rv == "join-drain" || rv == "join_drain" || rv == "drain")
                        residual = aura::orch::ResidualReclaimPreference::JoinDrain;
                    else if (rv == "defer")
                        residual = aura::orch::ResidualReclaimPreference::Defer;
                    else
                        residual = aura::orch::ResidualReclaimPreference::Report;
                } else if ((k == "max-retries" || k == "max_retries") && types::is_int(val)) {
                    max_retries =
                        static_cast<std::uint32_t>(std::max<std::int64_t>(0, types::as_int(val)));
                } else if ((k == "consecutive-fail-limit" || k == "consecutive_fail_limit") &&
                           types::is_int(val)) {
                    consecutive_fail_limit =
                        static_cast<std::uint32_t>(std::max<std::int64_t>(1, types::as_int(val)));
                } else if ((k == "retry-backoff-ms" || k == "retry_backoff_ms") &&
                           types::is_int(val)) {
                    retry_backoff_ms =
                        static_cast<std::uint32_t>(std::max<std::int64_t>(0, types::as_int(val)));
                } else if ((k == "batch-policy" || k == "failure-policy" ||
                            k == "failure_policy") &&
                           (types::is_string(val) || types::is_keyword(val) ||
                            types::is_symbol(val))) {
                    std::string bv = types::is_string(val) ? heap_str_from(ev.string_heap_, val)
                                                           : orch_keyword_key(val);
                    batch = parse_batch(bv);
                }
            }
            // Compose via C++ #2756 helper (bumps workflow_compose_total + class counters).
            const auto w = aura::orch::compose_workflow_policy(
                batch, residual, max_retries, consecutive_fail_limit, retry_backoff_ms);
            aura::orch::note_workflow_compose_aura();
            const auto ap = aura::orch::to_agent_policy(w);
            const auto pp = aura::orch::to_parallel_policy(w);
            auto push_str = [&ev](const char* s) -> EvalValue {
                auto idx = ev.push_string_heap(s);
                return make_string(idx);
            };
            // Projected fields usable as parallel-intend / scope-watch kwargs
            // (AC1 / AC4). Residual is advisory under Soft / Report (#2661);
            // production + explicit cancel/join-drain acts in apply_workflow
            // (#3206). Reclaim path unchanged.
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"ok", make_bool(true)},
                {"batch-policy", push_str(aura::orch::failure_policy_name(w.batch_policy))},
                // parallel-intend kwargs projection
                {"failure-policy", push_str(aura::orch::failure_policy_name(pp.failure_policy))},
                {"max-retries", make_int(static_cast<std::int64_t>(pp.max_retries))},
                // Issue #4784: a :max-retries the chosen batch policy does not
                // consume (anything but retry-n) used to vanish silently.
                // Echo what was asked and flag that it was ignored.
                {"max-retries-requested", make_int(static_cast<std::int64_t>(max_retries))},
                {"max-retries-ignored", make_bool(max_retries > 0 && w.batch_policy != FP::RetryN)},
                {"consecutive-fail-limit",
                 make_int(static_cast<std::int64_t>(pp.consecutive_fail_limit))},
                {"retry-backoff-ms", make_int(static_cast<std::int64_t>(pp.retry_backoff_ms))},
                {"fail-fast", make_bool(pp.fail_fast || w.batch_policy == FP::FailFast)},
                // scope-watch kwargs projection (agent stall policy)
                {"policy", push_str(aura::orch::agent_failure_action_name(ap.on_stall))},
                {"on-stall", push_str(aura::orch::agent_failure_action_name(ap.on_stall))},
                {"max-restarts", make_int(static_cast<std::int64_t>(ap.max_restarts))},
                {"consecutive-stall-limit",
                 make_int(static_cast<std::int64_t>(ap.consecutive_stall_limit))},
                {"restart-backoff-ms", make_int(static_cast<std::int64_t>(ap.restart_backoff_ms))},
                // Issue #4237: honest fuel face — a "restart-n" policy with
                // max_restarts == 0 is restart belief without re-spawn fuel
                // (join arm exhausts, watch arm skips). No new query key.
                {"restart-fuel-missing", make_bool(w.restart_fuel_missing)},
                // residual preference (advisory)
                {"residual", push_str(aura::orch::residual_preference_name(w.residual))},
                {"residual-action", push_str(aura::orch::residual_action_name(w.residual))},
                {"residual-cancel", make_bool(aura::orch::residual_prefers_cancel(w))},
                {"residual-defer", make_bool(aura::orch::residual_prefers_defer(w))},
                {"residual-join-drain", make_bool(aura::orch::residual_prefers_join_drain(w))},
                {"schema-3206", make_int(aura::orch::kWorkflowResidualActionIssue)},
                {"schema-aura-orch-k-workflow-residual-action",
                 make_int(aura::orch::kWorkflowResidualActionIssue)},
                {"issue-3206", make_int(aura::orch::kWorkflowResidualActionIssue)},
                {"signature-aura-orch-k-workflow-residual-action",
                 make_int(aura::orch::kWorkflowResidualActionIssue)},
                {"parallel-intend-kwargs-ready", make_bool(true)},
                {"scope-watch-kwargs-ready", make_bool(true)},
                {"schema", make_int(aura::orch::kWorkflowComposeAuraIssue)},
                {"schema-2756", make_int(aura::orch::kWorkflowFailurePolicyIssue)},
                {"schema-aura-orch-k-workflow-failure-policy",
                 make_int(aura::orch::kWorkflowFailurePolicyIssue)},
                {"issue-2756", make_int(aura::orch::kWorkflowFailurePolicyIssue)},
                {"signature-aura-orch-k-workflow-failure-policy",
                 make_int(aura::orch::kWorkflowFailurePolicyIssue)},
                {"schema-2843", make_int(aura::orch::kWorkflowComposeAuraIssue)},
                {"schema-aura-orch-k-workflow-compose-aura",
                 make_int(aura::orch::kWorkflowComposeAuraIssue)},
                {"issue-2843", make_int(aura::orch::kWorkflowComposeAuraIssue)},
                {"signature-aura-orch-k-workflow-compose-aura",
                 make_int(aura::orch::kWorkflowComposeAuraIssue)},
                {"schema-2539", make_int(aura::orch::kFailurePolicyBridgeIssue)},
                {"schema-aura-orch-k-failure-policy-bridge",
                 make_int(aura::orch::kFailurePolicyBridgeIssue)},
                {"wired", make_int(1)},
            };
            return build_orch_hash(kv);
        });
}
// Issue #5033: (orch:supervise-batch ...).
template <typename AddFn>
void RegSplitParts::register_supervise_batch_primitive(Evaluator& ev, AddFn& add) {
    auto build_orch_hash =
        [&ev](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
        return RegSplitParts::build_orch_hash(ev, kv);
    };
    auto orch_keyword_key = [&ev](const EvalValue& v) -> std::string {
        return RegSplitParts::orch_keyword_key(ev, v);
    };
    add("orch:supervise-batch",
        [&ev, build_orch_hash, orch_keyword_key](std::span<const EvalValue> a) -> EvalValue {
            if (a.size() < 2 ||
                !(types::is_pair(a[0]) || types::is_vector(a[0]) || types::is_void(a[0])) ||
                !types::is_hash(a[1])) {
                return make_primitive_error(
                    ev.string_heap_, ev.error_values_,
                    "orch:supervise-batch: usage "
                    "(orch:supervise-batch tasks policy [:stall-timeout-ms n] "
                    "[:watch-scope bool] [:region-keys vec])",
                    ev.primitive_error_counter_ptr());
            }
            // Issue #3495: parse kwargs with orch_keyword_key (keywords, not
            // string-only) so :watch-scope #f actually skips Phase B.
            std::uint32_t stall_timeout_ms = 0;
            bool watch_scope = true;
            std::vector<std::uint64_t> region_keys;
            for (std::size_t i = 2; i + 1 < a.size(); i += 2) {
                auto k = orch_keyword_key(a[i]);
                if (k == "stall-timeout-ms" && types::is_int(a[i + 1]))
                    stall_timeout_ms = static_cast<std::uint32_t>(
                        std::max<std::int64_t>(0, types::as_int(a[i + 1])));
                else if (k == "watch-scope" && types::is_bool(a[i + 1]))
                    watch_scope = types::as_bool(a[i + 1]);
                else if ((k == "region-keys" || k == "region_keys") && types::is_vector(a[i + 1])) {
                    // Issue #3926 / #4000: forward :region-keys onto child
                    // specs / no-watch intend. Host-supplied only — never
                    // invent keys when the kwarg is absent.
                    auto rvidx = types::as_vector_idx(a[i + 1]);
                    if (rvidx < ev.vector_heap_.size()) {
                        region_keys.clear();
                        for (auto& e : ev.vector_slot(VectorSlotId::from_size(rvidx))) {
                            if (types::is_int(e))
                                region_keys.push_back(static_cast<std::uint64_t>(
                                    std::max<std::int64_t>(0, types::as_int(e))));
                            else
                                region_keys.push_back(0);
                        }
                    }
                }
            }
            auto hash_lookup = [&ev](const EvalValue& h, std::string_view key) -> EvalValue {
                if (!types::is_hash(h))
                    return {};
                std::scoped_lock hlock(ev.hash_tables_mutex());
                auto hidx = types::as_hash_idx(h);
                if (hidx >= g_hash_tables.size() || !g_hash_tables[hidx])
                    return {};
                auto* ht = g_hash_tables[hidx];
                auto meta = ht->metadata();
                auto keys = ht->keys();
                auto vals = ht->values();
                auto hcap = ht->capacity;
                for (std::size_t si = 0; si < hcap; ++si) {
                    // Issue #4612: a deleted slot (tombstone) is not a live key.
                    if (!::aura::compiler::hash::hash_slot_is_live(meta[si]))
                        continue;
                    EvalValue ke{};
                    ke.val = keys[si];
                    if (!types::is_string(ke))
                        continue;
                    if (heap_str_from(ev.string_heap_, ke) != key)
                        continue;
                    EvalValue ve{};
                    ve.val = vals[si];
                    return ve;
                }
                return {};
            };
            using FP = aura::serve::parallel_orch::FailurePolicy;
            auto parse_batch = [](std::string_view v) -> FP {
                while (!v.empty() && v[0] == ':')
                    v = v.substr(1);
                if (v == "fail-fast" || v == "fail_fast")
                    return FP::FailFast;
                if (v == "collect-all" || v == "collect_all")
                    return FP::CollectAll;
                if (v == "retry-n" || v == "retry_n" || v == "retry")
                    return FP::RetryN;
                if (v == "circuit-breaker" || v == "circuit_breaker" || v == "circuit")
                    return FP::CircuitBreaker;
                return FP::CollectAll;
            };
            auto parse_residual = [](std::string_view rv) -> aura::orch::ResidualReclaimPreference {
                while (!rv.empty() && rv[0] == ':')
                    rv = rv.substr(1);
                if (rv == "cancel" || rv == "cancel-on-residual")
                    return aura::orch::ResidualReclaimPreference::Cancel;
                if (rv == "join-drain" || rv == "join_drain" || rv == "drain")
                    return aura::orch::ResidualReclaimPreference::JoinDrain;
                if (rv == "defer")
                    return aura::orch::ResidualReclaimPreference::Defer;
                return aura::orch::ResidualReclaimPreference::Report;
            };
            FP batch = FP::CollectAll;
            auto residual = aura::orch::ResidualReclaimPreference::Report;
            std::uint32_t max_retries = 0;
            std::uint32_t consecutive_fail_limit = 3;
            std::uint32_t retry_backoff_ms = 0;
            {
                auto try_fp = hash_lookup(a[1], "failure-policy");
                if (!types::is_string(try_fp) && !types::is_keyword(try_fp) &&
                    !types::is_symbol(try_fp))
                    try_fp = hash_lookup(a[1], "batch-policy");
                if (types::is_string(try_fp) || types::is_keyword(try_fp) ||
                    types::is_symbol(try_fp)) {
                    std::string bv = types::is_string(try_fp)
                                         ? heap_str_from(ev.string_heap_, try_fp)
                                         : orch_keyword_key(try_fp);
                    batch = parse_batch(bv);
                }
                auto rv = hash_lookup(a[1], "residual");
                if (types::is_string(rv) || types::is_keyword(rv) || types::is_symbol(rv)) {
                    std::string rs = types::is_string(rv) ? heap_str_from(ev.string_heap_, rv)
                                                          : orch_keyword_key(rv);
                    residual = parse_residual(rs);
                }
                auto iv = hash_lookup(a[1], "max-retries");
                if (types::is_int(iv))
                    max_retries =
                        static_cast<std::uint32_t>(std::max<std::int64_t>(0, types::as_int(iv)));
                iv = hash_lookup(a[1], "consecutive-fail-limit");
                if (types::is_int(iv))
                    consecutive_fail_limit =
                        static_cast<std::uint32_t>(std::max<std::int64_t>(1, types::as_int(iv)));
                iv = hash_lookup(a[1], "retry-backoff-ms");
                if (types::is_int(iv))
                    retry_backoff_ms =
                        static_cast<std::uint32_t>(std::max<std::int64_t>(0, types::as_int(iv)));
            }
            // Policy hash is not dropped: compose → to_parallel_policy /
            // to_agent_policy inside apply_workflow.
            const auto w = aura::orch::compose_workflow_policy(
                batch, residual, max_retries, consecutive_fail_limit, retry_backoff_ms);
            std::vector<std::uint64_t> cids;
            if (types::is_vector(a[0])) {
                auto vidx = types::as_vector_idx(a[0]);
                if (vidx < ev.vector_heap_.size()) {
                    for (auto& e : ev.vector_slot(VectorSlotId::from_size(vidx))) {
                        if (types::is_closure(e))
                            cids.push_back(types::as_closure_id(e));
                    }
                }
            } else if (types::is_pair(a[0])) {
                EvalValue cur = a[0];
                while (types::is_pair(cur)) {
                    auto pidx = types::as_pair_idx(cur);
                    if (pidx >= ev.pairs_.size())
                        break;
                    auto e = ev.pairs_.load_car(PairSlotId::from_size(pidx));
                    if (types::is_closure(e))
                        cids.push_back(types::as_closure_id(e));
                    cur = ev.pairs_.load_cdr(PairSlotId::from_size(pidx));
                }
            }
            (void)orch_scheduler();
            auto& root =
                aura::orch::get_or_create_agent_scope(static_cast<void*>(&ev), orch_scheduler());
            // Issue #3726: one population per apply_workflow call. Closures
            // were never AgentScope::spawn'd into the session root that
            // Phase B watch_all / Phase C cancel_all walked, so RestartN /
            // Cancel hit unrelated orch:scope-spawn agents (S). Dedicated
            // child: watch/join/cancel/RestartN stay on this batch; root S
            // is untouched. Issue #3803: AgentSpec.region_key exists for
            // join/workflow observe; Phase A TaskSpec still defaults 0
            // (Serialized) unless the host supplies :region-keys.
            auto& child = root.spawn_child();
            SuperviseBatchState st;
            st.stall_timeout_ms = stall_timeout_ms;
            st.watch_scope = watch_scope;
            st.region_keys = std::move(region_keys);
            st.batch = batch;
            st.residual = residual;
            st.max_retries = max_retries;
            st.retry_backoff_ms = retry_backoff_ms;
            st.w = w;
            st.cids = std::move(cids);
            RegSplitParts::supervise_batch_arm(ev, a, root, child, st);
            return RegSplitParts::supervise_batch_apply(ev, root, child, st, build_orch_hash);
        });
}
// Issue #5033: orch:supervise-batch Phase A / watch arm phase.
template <typename Root, typename Child>
void RegSplitParts::supervise_batch_arm(Evaluator& ev, std::span<const EvalValue> a, Root& root,
                                        Child& child, SuperviseBatchState& st) {
    using FP = aura::serve::parallel_orch::FailurePolicy;
    auto& stall_timeout_ms = st.stall_timeout_ms;
    auto& watch_scope = st.watch_scope;
    auto& region_keys = st.region_keys;
    auto& batch = st.batch;
    auto& residual = st.residual;
    auto& max_retries = st.max_retries;
    auto& retry_backoff_ms = st.retry_backoff_ms;
    auto& w = st.w;
    auto& cids = st.cids;
    // Issue #4444: batch child only. Hard-deny returns *this;
    // do not mark the session root. Explicit orch:scope-child
    // stays unmarked.
    if (&child != &root)
        child.mark_ephemeral_batch_child();
    std::vector<aura::serve::parallel_orch::TaskSpec> tasks;
    auto rkey_at = [&region_keys](std::size_t i) -> std::uint64_t {
        return i < region_keys.size() ? region_keys[i] : 0;
    };
    std::vector<aura::serve::parallel_orch::TaskSpec> iso_probe(cids.size());
    for (std::size_t i = 0; i < cids.size(); ++i)
        iso_probe[i].region_key = rkey_at(i);
    const auto iso_dec = aura::serve::parallel_orch::decide_isolation(
        aura::serve::parallel_orch::ParallelPolicy{}, iso_probe, /*pure_mode=*/false);
    const bool prod = aura::compiler::typed_audit::production_defaults_active();
    // Issue #4423: SingleWriter does not skip agent_apply_mu_ from a
    // non-zero key. RegionExclusive skip requires ScopedParallel.
    const bool skip_mu =
        iso_dec.level == aura::serve::parallel_orch::IsolationLevel::RegionConcurrent && prod &&
        ev.workspace_region_concurrency_enabled() && ev.scoped_parallel_enabled();
    const int caller_apply_hold = effective_agent_apply_hold();
    // Issue #4394: production, and not already inside the spawn
    // gate. Soft / Off and nested re-entry use the helper's
    // non-gate arm (shared ev.agent_apply_mu_, or the outer hold).
    const bool use_eval_gate = caller_apply_hold == 0 && prod;
    // Issue #4000: same TLS stamp as parallel-intend #3840 so
    // try_acquire → try_acquire_for_region when keys are live.
    // Always stamp a non-zero key; skip_mu still batch-gated.
    struct SuperviseRegionTls {
        explicit SuperviseRegionTls(std::uint64_t k) {
            if (k != 0)
                Evaluator::note_parallel_task_region_key(k);
        }
        SuperviseRegionTls(const SuperviseRegionTls&) = delete;
        SuperviseRegionTls& operator=(const SuperviseRegionTls&) = delete;
        SuperviseRegionTls(SuperviseRegionTls&&) = delete;
        SuperviseRegionTls& operator=(SuperviseRegionTls&&) = delete;
        ~SuperviseRegionTls() { Evaluator::clear_parallel_task_region_key(); }
    };
    // Issue #4723: the watch arm's Phase A is empty by design
    // (#3726 / #4050): the closures are AgentSpec bodies owned by the
    // batch child, so BatchResult carries ok-count/err-count = 0 and
    // status Ok no matter what those bodies did. Tally the real
    // per-task outcome on the body side (atomics -- bodies run on
    // scheduler workers) and project it onto the batch face once the
    // join below has observed them. A body that never applied
    // (closure reclaimed / gate skip) is a failure, never a silent ok.
    // Issue #4784: the watch arm (default) never re-ran a throwing
    // task -- RetryN only armed scope RestartN, which fires on stall /
    // join-fail, not on a body that returned an error. Mirror the
    // parallel_intend #2007 loop: up to max_retries extra applies.
    const std::uint32_t watch_max_attempts = batch == FP::RetryN ? max_retries + 1u : 1u;
    auto tally = std::make_shared<SuperviseTally>();
    if (watch_scope) {
        // Spawn into the child so watch_all / RestartN have specs_
        // + handles. Empty Phase A so closures do not run twice.
        for (std::size_t ti = 0; ti < cids.size(); ++ti) {
            const auto cid = cids[ti];
            const auto rkey = rkey_at(ti);
            aura::orch::AgentSpec spec;
            spec.name = "supervise-batch-" + std::to_string(ti);
            spec.region_key = rkey;
            spec.body = [&ev, cid, rkey, skip_mu, use_eval_gate, caller_apply_hold, tally,
                         watch_max_attempts, retry_backoff_ms]() {
                // Issue #4723: record what this task actually did
                // so the watch face can report real counts.
                bool applied = false;
                for (std::uint32_t attempt = 0; attempt < watch_max_attempts && !applied;
                     ++attempt) {
                    if (attempt > 0) {
                        // Issue #4784: RetryN extra attempt.
                        if (aura::serve::g_current_fiber &&
                            aura::serve::g_current_fiber->is_cancel_requested())
                            break;
                        if (!agent_cid_live(ev, cid))
                            break;
                        tally->retries.fetch_add(1, std::memory_order_relaxed);
                        aura::serve::parallel_orch::g_parallel_orch_stats.retries_performed
                            .fetch_add(1, std::memory_order_relaxed);
                        if (retry_backoff_ms > 0)
                            aura::orch::fiber_sleep_ms(retry_backoff_ms);
                    }
                    try {
                        SuperviseRegionTls region_tls(rkey);
                        run_supervised_apply(
                            ev, skip_mu, use_eval_gate, caller_apply_hold, rkey, [&] {
                                if (!agent_cid_live(ev, cid)) {
                                    agent_note_closure_freed_call(ev);
                                    return;
                                }
                                auto opt = ev.apply_closure(cid, {});
                                applied = opt.has_value() && !types::is_error(*opt);
                                // Issue #4050: stamp body progress on this
                                // one-shot slot (coop registration is
                                // fiber-local, #2540). Progress at
                                // apply_closure return is enough: the body
                                // then exits, so the fiber clock reads Done
                                // instead of a stale injected coop window.
                                (void)aura::orch::agent_poll();
                            });
                    } catch (...) {
                        applied = false;
                        // [SILENCE-PRIM-#3726] agent body errors surface
                        // via join/status only (#1669 class B).
                    }
                }
                if (applied)
                    tally->ok.fetch_add(1, std::memory_order_relaxed);
                else
                    tally->err.fetch_add(1, std::memory_order_relaxed);
            };
            // Issue #4725: same pending-body pin as orch:scope-spawn
            // -- the one-shot closure is a tree-walker temporary and
            // the #4713 reclaim could erase it before apply.
            spec.body_evaluator = static_cast<void*>(&ev);
            spec.body_closure_id = cid;
            spec.attach_mailbox = true;
            spec.mailbox_high_water = kTwoHundredFiftySix;
            spec.mutation_boundary = false;
            // Issue #4050: the closure wrapper never calls
            // agent_poll / orch:agent-touch, so the fiber (not the
            // #2585 injected coop window) is the body clock on this
            // one-shot slot. watch_agent_liveness then reads
            // finished → Done / running → Alive instead of
            // cancelling a long closure as Stalled.
            spec.body_clock_from_fiber = true;
            spec.tenant_id = ev.capability_tenant_id();
            (void)child.spawn(std::move(spec));
        }
    } else {
        // watch-scope=#f: keep parallel_intend so FailFast residual
        // still fires (#3495 AC1). Phase C cancel_all hits this
        // child (no session-root agent S).
        tasks.reserve(cids.size());
        for (std::size_t ti = 0; ti < cids.size(); ++ti) {
            const auto cid = cids[ti];
            const auto rkey = rkey_at(ti);
            aura::serve::parallel_orch::TaskSpec ts;
            ts.region_key = rkey;
            ts.body = [&ev, cid, ti, rkey, skip_mu, use_eval_gate,
                       caller_apply_hold]() -> aura::serve::parallel_orch::TaskResult {
                SuperviseRegionTls region_tls(rkey);
                aura::serve::parallel_orch::TaskResult tr;
                tr.task_index = ti;
                run_supervised_apply(ev, skip_mu, use_eval_gate, caller_apply_hold, rkey, [&] {
                    auto opt = ev.apply_closure(cid, {});
                    if (!opt) {
                        tr.ok = false;
                        tr.error = "apply-failed";
                    } else if (types::is_error(*opt)) {
                        tr.ok = false;
                        tr.error = "task-error";
                    }
                });
                return tr;
            };
            tasks.push_back(std::move(ts));
        }
    }
    st.tasks = std::move(tasks);
    st.tally = tally;
    st.skip_mu = skip_mu;
}
// Issue #5033: orch:supervise-batch apply_workflow + projection phase.
template <typename Root, typename Child, typename BuildOrchHash>
EvalValue RegSplitParts::supervise_batch_apply(Evaluator& ev, Root& root, Child& child,
                                               SuperviseBatchState& st,
                                               BuildOrchHash& build_orch_hash) {
    using FP = aura::serve::parallel_orch::FailurePolicy;
    auto& stall_timeout_ms = st.stall_timeout_ms;
    auto& watch_scope = st.watch_scope;
    auto& region_keys = st.region_keys;
    auto& batch = st.batch;
    auto& residual = st.residual;
    auto& max_retries = st.max_retries;
    auto& retry_backoff_ms = st.retry_backoff_ms;
    auto& w = st.w;
    auto& cids = st.cids;
    auto& tasks = st.tasks;
    auto& tally = st.tally;
    auto& skip_mu = st.skip_mu;
    // Issue #3495: closed loop is apply_workflow (Phase A/B/C).
    // Issue #3726: pass the child, never the session root.
    auto r = aura::orch::apply_workflow(orch_scheduler(), child, tasks, w, stall_timeout_ms,
                                        watch_scope);
    // Issue #3803: workflow hash isolation surface. watch-scope
    // path spawns into child (empty Phase A) — observe child
    // specs_; parallel Phase A uses BatchResult (#3528).
    aura::orch::ScopeIsolationObservation wf_iso{};
    if (watch_scope) {
        wf_iso = child.observe_isolation();
    } else {
        wf_iso.decision.level = r.batch.isolation_level;
        wf_iso.decision.region_concurrent_eligible = r.batch.region_concurrent_eligible;
        wf_iso.decision.distinct_nonzero_region_keys = r.batch.distinct_nonzero_region_keys;
        wf_iso.agent_count = static_cast<std::uint32_t>(tasks.size());
        const bool production = aura::compiler::typed_audit::production_defaults_active();
        wf_iso.region_key_missing = aura::serve::parallel_orch::region_key_missing_serialized(
            wf_iso.decision, /*pure_mode=*/false, tasks.size(), production);
    }
    if (wf_iso.region_key_missing) {
        aura::serve::parallel_orch::g_parallel_orch_stats.region_key_missing_serialized_total
            .fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #4050: close the supervise child on the watch-scope path.
    // Issue #4723: the join is now unconditional (was production-only).
    // The watch arm is the default mode, and without the wait the prim
    // returned before any batch body ran while still reporting Ok /
    // ok-count=0 / err-count=0 — a failing task was invisible. Waiting
    // is what makes the tally below describe tasks that ran. The wait
    // budget is the existing ~AgentScope SSOT (kDefaultJoinDrainMs) and
    // the post-wait cleanup is the residual drain budget
    // (kResidualJoinDrainMs) that routes through
    // complete_agent_join_cleanup / ensure_reclaimed_cleanup — so a
    // finished closure releases its arena reservation / directory row
    // before the prim returns instead of waiting for ~Evaluator. A body
    // still live after the budget keeps the #2661 must-wait / abandon
    // path (no early free) and is reported as an unsettled task.
    // The explicit ReportOnly join policy keeps this close from
    // cancelling, restarting or replacing a live body (#2585 / #2661).
    std::uint64_t watch_join_budget_ms = 0;
    if (watch_scope) {
        aura::orch::JoinPolicy join_policy{};
        // Issue #4723: an explicit :stall-timeout-ms can only EXTEND
        // the wait, never shorten it below the ~AgentScope default —
        // the kwarg historically tuned stall detection and must not
        // start timing out ordinary batches.
        watch_join_budget_ms =
            std::max<std::uint64_t>(stall_timeout_ms, aura::orch::kDefaultJoinDrainMs);
        join_policy.primary_ms = watch_join_budget_ms;
        join_policy.drain_ms = aura::orch::kResidualJoinDrainMs;
        aura::orch::AgentFailurePolicy join_observe{};
        join_observe.on_stall = aura::orch::AgentFailureAction::ReportOnly;
        join_observe.on_join_fail = aura::orch::AgentFailureAction::ReportOnly;
        join_observe.max_restarts = 0;
        (void)child.join_all(join_policy, join_observe);
    }
    // Issue #4444: production drops this batch child once it has
    // no live / must_wait / deferred handle. ~AgentScope
    // unregisters the scheduler observer and frees the bp gauge.
    // A pending child stays until sweep. Soft/Off is a no-op.
    // Do not use `child` after this call.
    root.retire_idle_ephemeral_child(&child);
    using aura::serve::parallel_orch::BatchStatus;
    // Issue #4723: project the body tally onto the batch face. The
    // watch arm's BatchResult is empty by construction (#3726), so
    // ok-count / err-count / status must come from what the bodies
    // reported. Unsettled slots (join budget exhausted, body still
    // live) count as errors: an unfinished task is not a success.
    std::uint32_t watch_ok_count = 0;
    std::uint32_t watch_err_count = 0;
    bool watch_incomplete = false;
    if (watch_scope) {
        const auto total = static_cast<std::uint32_t>(cids.size());
        watch_ok_count = std::min(tally->ok.load(std::memory_order_relaxed), total);
        watch_err_count = tally->err.load(std::memory_order_relaxed);
        if (watch_ok_count + watch_err_count != total) {
            // Either the join budget expired with bodies still live
            // (settled < total) or a RestartN generation added a
            // second outcome (settled > total). Clamp to the batch.
            watch_incomplete = watch_ok_count + watch_err_count < total;
            watch_err_count = total - watch_ok_count;
        }
        r.batch.ok_count = watch_ok_count;
        r.batch.err_count = watch_err_count;
        if (watch_incomplete) {
            r.batch.status = BatchStatus::Timeout;
        } else if (watch_err_count > 0) {
            r.batch.status = BatchStatus::Partial;
            aura::serve::parallel_orch::g_parallel_orch_stats.batch_partial_total.fetch_add(
                1, std::memory_order_relaxed);
            r.residual_observed = true;
        } else {
            r.batch.status = BatchStatus::Ok;
        }
    }
    // Issue #4050: ok is false when production RestartN cancelled or
    // skipped a still-live supervise body (drain-deferred replace /
    // spawn-admit deny / non-restartable-spec skip) or left a slot
    // stalled (scope_stalled). A green batch status alone must not
    // hide a dropped, deferred or still-live child body.
    const bool restart_dirty = r.restart_deferred_body_live > 0 || r.restart_denied > 0 ||
                               r.restart_skipped_no_spec > 0 || r.scope_stalled > 0;
    const bool supervise_ok =
        (r.batch.status == BatchStatus::Ok) &&
        !(aura::compiler::typed_audit::production_defaults_active() && restart_dirty);
    const char* status_str = "invalid";
    switch (r.batch.status) {
        case BatchStatus::Ok:
            status_str = "ok";
            break;
        case BatchStatus::Partial:
            status_str = "partial";
            break;
        case BatchStatus::Timeout:
            status_str = "timeout";
            break;
        case BatchStatus::FailFast:
            status_str = "fail-fast";
            break;
        case BatchStatus::Invalid:
            status_str = "invalid";
            break;
        case BatchStatus::QuotaExceeded:
            status_str = "quota-exceeded";
            break;
    }
    auto push_str = [&ev](const char* s) -> EvalValue {
        auto idx = ev.push_string_heap(s);
        return make_string(idx);
    };
    const auto apply_total =
        aura::orch::g_orch_module_stats.workflow_apply_total.load(std::memory_order_relaxed);
    // Issue #3926 / #4000: never advertise region-concurrent while
    // apply is 1-wide (watch empty Phase A / unkeyed / Soft).
    // Production + RegionConcurrent + workspace + ScopedParallel
    // skip_mu keeps the decide_isolation level (same face as
    // parallel-intend #3840). SingleWriter leaves skip_mu false
    // (#4423), so this hash collapses to Serialized.
    if (!skip_mu)
        wf_iso.decision.level = aura::serve::parallel_orch::IsolationLevel::Serialized;
    const char* iso_cstr = aura::serve::parallel_orch::isolation_level_cstr(wf_iso.decision.level);
    std::vector<std::pair<std::string, EvalValue>> kv = {
        {"ok", make_bool(supervise_ok)},
        {"ok-count", make_int(static_cast<std::int64_t>(r.batch.ok_count))},
        {"err-count", make_int(static_cast<std::int64_t>(r.batch.err_count))},
        {"status", push_str(status_str)},
        {"residual-observed", make_bool(r.residual_observed)},
        {"residual-acted", make_bool(r.residual_acted)},
        {"residual-action", push_str(r.residual_action)},
        {"scope-watch-called", make_bool(r.scope_watch_called)},
        {"watch-scope", make_bool(watch_scope)},
        {"stall-timeout-ms", make_int(static_cast<std::int64_t>(stall_timeout_ms))},
        {"apply-total", make_int(static_cast<std::int64_t>(apply_total))},
        // Issue #4784: RetryN re-applies this call performed (watch
        // arm tally; parallel arm BatchResult retries).
        {"retry-count", make_int(static_cast<std::int64_t>(
                            watch_scope ? tally->retries.load(std::memory_order_relaxed)
                                        : r.batch.retries_performed))},
        {"max-retries-effective",
         make_int(static_cast<std::int64_t>(batch == FP::RetryN ? max_retries : 0))},
        {"schema", make_int(aura::orch::kWorkflowApplySugarIssue)},
        {"schema-2852", make_int(aura::orch::kWorkflowApplySugarIssue)},
        {"schema-aura-orch-k-workflow-apply-sugar", make_int(aura::orch::kWorkflowApplySugarIssue)},
        {"schema-3206", make_int(aura::orch::kWorkflowResidualActionIssue)},
        {"schema-aura-orch-k-workflow-residual-action",
         make_int(aura::orch::kWorkflowResidualActionIssue)},
        {"schema-3495", make_int(aura::orch::kSuperviseBatchApplyIssue)},
        {"schema-aura-orch-k-supervise-batch-apply",
         make_int(aura::orch::kSuperviseBatchApplyIssue)},
        {"issue-3495", make_int(aura::orch::kSuperviseBatchApplyIssue)},
        {"signature-aura-orch-k-supervise-batch-apply",
         make_int(aura::orch::kSuperviseBatchApplyIssue)},
        // Issue #3803: additive isolation-level / region-key-missing
        // on workflow hash (no new query key).
        {"isolation-level", push_str(iso_cstr)},
        {"isolation-level-wired", make_int(1)},
        {"eval-serialized", make_bool(!skip_mu)},
        {"region-key-missing", make_bool(wf_iso.region_key_missing)},
        {"region-key-missing-serialized", make_int(wf_iso.region_key_missing ? 1 : 0)},
        {"distinct-region-keys",
         make_int(static_cast<std::int64_t>(wf_iso.decision.distinct_nonzero_region_keys))},
        {"schema-3803", make_int(aura::orch::kAgentScopeRegionKeyIsolationIssue)},
        {"schema-aura-orch-k-agent-scope-region-key-isolation",
         make_int(aura::orch::kAgentScopeRegionKeyIsolationIssue)},
        {"issue-3803", make_int(aura::orch::kAgentScopeRegionKeyIsolationIssue)},
        {"signature-aura-orch-k-agent-scope-region-key-isolation",
         make_int(aura::orch::kAgentScopeRegionKeyIsolationIssue)},
        {"schema-4000", make_int(aura::orch::kSuperviseBatchRegionKeysIssue)},
        {"schema-aura-orch-k-supervise-batch-region-keys",
         make_int(aura::orch::kSuperviseBatchRegionKeysIssue)},
        {"issue-4000", make_int(aura::orch::kSuperviseBatchRegionKeysIssue)},
        {"signature-aura-orch-k-supervise-batch-region-keys",
         make_int(aura::orch::kSuperviseBatchRegionKeysIssue)},
        // Issue #4050: supervision outcome (additive keys, no new
        // query key). scope-stalled counts one-shot supervise slots
        // routed through the Closed arm with a live restartable spec;
        // restart-* mirror the watch-path RestartN outcome.
        {"scope-stalled", make_int(static_cast<std::int64_t>(r.scope_stalled))},
        {"restart-ok", make_int(static_cast<std::int64_t>(r.restart_ok))},
        {"restart-denied", make_int(static_cast<std::int64_t>(r.restart_denied))},
        {"restart-skipped-no-spec", make_int(static_cast<std::int64_t>(r.restart_skipped_no_spec))},
        {"restart-deferred-body-live",
         make_int(static_cast<std::int64_t>(r.restart_deferred_body_live))},
        {"schema-4050", make_int(aura::orch::kSuperviseBatchScopeJoinIssue)},
        {"schema-aura-orch-k-supervise-batch-scope-join",
         make_int(aura::orch::kSuperviseBatchScopeJoinIssue)},
        {"issue-4050", make_int(aura::orch::kSuperviseBatchScopeJoinIssue)},
        {"signature-aura-orch-k-supervise-batch-scope-join",
         make_int(aura::orch::kSuperviseBatchScopeJoinIssue)},
    };
    return build_orch_hash(kv);
}
// Issue #5033: (orch:run-workflow ...).
template <typename AddFn>
void RegSplitParts::register_run_workflow_primitive(Evaluator& ev, AddFn& add) {
    auto build_orch_hash =
        [&ev](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
        return RegSplitParts::build_orch_hash(ev, kv);
    };
    auto orch_keyword_key = [&ev](const EvalValue& v) -> std::string {
        return RegSplitParts::orch_keyword_key(ev, v);
    };
    // Issue #2974: multi-stage workflow primitive. Ordered stages over
    // parallel_intend + optional scope watch + residual observe-only.
    //   (orch:run-workflow stages
    //      [:residual 'report|'cancel|'defer])
    //     → hash {ok, stages, stages-ok, stages-failed, stopped-at,
    //             residual-observed, schema-2974}
    // Each stage entry is a hash: tasks + optional :failure-policy /
    // :max-concurrency / :timeout-ms / :watch-scope / :stop-on-fail.
    // Soft never hard-denies empty stages. No AgentRegistry / saga / WAL.
    // Issue #4401: outer ok is #f when any stage status is not ok
    // (invalid / fail-fast / quota-exceeded / partial / timeout).
    // :watch-scope and production residual cancel|join-drain act on this
    // run's child AgentScope, not the session root (#3726 model).
    // Soft / Report / Defer stay observe-only (#2661 / #3206).
    add("orch:run-workflow",
        [&ev, build_orch_hash, orch_keyword_key](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty() ||
                (!types::is_vector(a[0]) && !types::is_pair(a[0]) && !types::is_void(a[0]))) {
                return make_primitive_error(ev.string_heap_, ev.error_values_,
                                            "orch:run-workflow: usage "
                                            "(orch:run-workflow stages [:residual r])",
                                            ev.primitive_error_counter_ptr());
            }
            auto residual = aura::orch::ResidualReclaimPreference::Report;
            for (std::size_t i = 1; i + 1 < a.size(); i += 2) {
                auto k = orch_keyword_key(a[i]);
                auto& val = a[i + 1];
                if (k == "residual" &&
                    (types::is_string(val) || types::is_keyword(val) || types::is_symbol(val))) {
                    std::string rv = types::is_string(val) ? heap_str_from(ev.string_heap_, val)
                                                           : orch_keyword_key(val);
                    while (!rv.empty() && rv[0] == ':')
                        rv = rv.substr(1);
                    if (rv == "cancel" || rv == "cancel-on-residual")
                        residual = aura::orch::ResidualReclaimPreference::Cancel;
                    else if (rv == "join-drain" || rv == "join_drain" || rv == "drain")
                        residual = aura::orch::ResidualReclaimPreference::JoinDrain;
                    else if (rv == "defer")
                        residual = aura::orch::ResidualReclaimPreference::Defer;
                    else
                        residual = aura::orch::ResidualReclaimPreference::Report;
                }
            }
            std::vector<EvalValue> stage_hashes;
            if (types::is_vector(a[0])) {
                auto vidx = types::as_vector_idx(a[0]);
                if (vidx < ev.vector_heap_.size()) {
                    for (auto& e : ev.vector_slot(VectorSlotId::from_size(vidx)))
                        stage_hashes.push_back(e);
                }
            } else if (types::is_pair(a[0])) {
                EvalValue cur = a[0];
                while (types::is_pair(cur)) {
                    auto pidx = types::as_pair_idx(cur);
                    if (pidx >= ev.pairs_.size())
                        break;
                    stage_hashes.push_back(ev.pairs_.load_car(PairSlotId::from_size(pidx)));
                    cur = ev.pairs_.load_cdr(PairSlotId::from_size(pidx));
                }
            }
            return RegSplitParts::run_workflow_stages(ev, stage_hashes, residual, build_orch_hash,
                                                      orch_keyword_key);
        });
}
// Issue #5033: orch:run-workflow stage loop (phase).
template <typename Residual, typename BuildOrchHash, typename OrchKeywordKey>
EvalValue RegSplitParts::run_workflow_stages(Evaluator& ev, std::vector<EvalValue>& stage_hashes,
                                             Residual residual, BuildOrchHash& build_orch_hash,
                                             OrchKeywordKey& orch_keyword_key) {
    auto hash_lookup = [&ev](const EvalValue& h, std::string_view key) -> EvalValue {
        if (!types::is_hash(h))
            return {};
        std::scoped_lock hlock(ev.hash_tables_mutex());
        auto hidx = types::as_hash_idx(h);
        if (hidx >= g_hash_tables.size() || !g_hash_tables[hidx])
            return {};
        auto* ht = g_hash_tables[hidx];
        auto meta = ht->metadata();
        auto keys = ht->keys();
        auto vals = ht->values();
        auto hcap = ht->capacity;
        for (std::size_t si = 0; si < hcap; ++si) {
            // Issue #4612: a deleted slot (tombstone) is not a live key.
            if (!::aura::compiler::hash::hash_slot_is_live(meta[si]))
                continue;
            EvalValue ke{};
            ke.val = keys[si];
            if (!types::is_string(ke))
                continue;
            if (heap_str_from(ev.string_heap_, ke) != key)
                continue;
            EvalValue ve{};
            ve.val = vals[si];
            return ve;
        }
        return {};
    };
    using FP = aura::serve::parallel_orch::FailurePolicy;
    auto parse_batch = [](std::string_view v) -> FP {
        while (!v.empty() && v[0] == ':')
            v = v.substr(1);
        if (v == "fail-fast" || v == "fail_fast")
            return FP::FailFast;
        if (v == "collect-all" || v == "collect_all")
            return FP::CollectAll;
        if (v == "retry-n" || v == "retry_n" || v == "retry")
            return FP::RetryN;
        if (v == "circuit-breaker" || v == "circuit_breaker" || v == "circuit")
            return FP::CircuitBreaker;
        return FP::CollectAll;
    };
    auto intend = ev.primitives_.lookup("parallel-intend");
    aura::orch::g_orch_module_stats.workflow_run_total.fetch_add(1, std::memory_order_relaxed);
    std::uint32_t stages_ok = 0;
    std::uint32_t stages_failed = 0;
    std::uint32_t stopped_at = 0;
    bool residual_observed = false;
    const char* residual_action = "observe";
    std::vector<EvalValue> stage_out;
    stage_out.reserve(stage_hashes.size());
    (void)orch_scheduler();
    auto& wf_root =
        aura::orch::get_or_create_agent_scope(static_cast<void*>(&ev), orch_scheduler());
    // Issue #4401: one child per run. watch_all and production
    // residual cancel|join-drain stay on this child. Stage bodies
    // still call parallel-intend below; this prim does not
    // recompute isolation or bypass region-key deny. Session-root
    // agents are not cancelled, joined, or RestartN'd.
    auto& wf_scope = wf_root.spawn_child();
    // Issue #4444: this run's child only. Do not mark a
    // hard-deny stub (*this) or an orch:scope-child.
    if (&wf_scope != &wf_root)
        wf_scope.mark_ephemeral_batch_child();
    auto push_str = [&ev](const char* s) -> EvalValue {
        auto idx = ev.push_string_heap(s);
        return make_string(idx);
    };
    for (std::size_t i = 0; i < stage_hashes.size(); ++i) {
        const auto& sh = stage_hashes[i];
        FP batch = FP::CollectAll;
        std::uint32_t max_retries = 0;
        std::uint32_t consecutive_fail_limit = 3;
        std::uint32_t retry_backoff_ms = 0;
        std::uint32_t max_concurrency = 8;
        std::uint32_t timeout_ms = 0;
        bool watch_scope = false;
        bool stop_on_fail = true;
        EvalValue tasks_ev{};
        // Issue #4878: optional stage-level region-keys, forwarded
        // verbatim to parallel-intend (#3353/#4000). A multi-task
        // stage under the production default was rejected as
        // invalid with no way to supply the keys.
        EvalValue region_keys_ev{};
        if (types::is_hash(sh)) {
            auto try_fp = hash_lookup(sh, "failure-policy");
            if (!types::is_string(try_fp) && !types::is_keyword(try_fp) &&
                !types::is_symbol(try_fp))
                try_fp = hash_lookup(sh, "batch-policy");
            if (types::is_string(try_fp) || types::is_keyword(try_fp) || types::is_symbol(try_fp)) {
                std::string bv = types::is_string(try_fp) ? heap_str_from(ev.string_heap_, try_fp)
                                                          : orch_keyword_key(try_fp);
                batch = parse_batch(bv);
            }
            auto iv = hash_lookup(sh, "max-retries");
            if (types::is_int(iv))
                max_retries =
                    static_cast<std::uint32_t>(std::max<std::int64_t>(0, types::as_int(iv)));
            iv = hash_lookup(sh, "consecutive-fail-limit");
            if (types::is_int(iv))
                consecutive_fail_limit =
                    static_cast<std::uint32_t>(std::max<std::int64_t>(1, types::as_int(iv)));
            iv = hash_lookup(sh, "retry-backoff-ms");
            if (types::is_int(iv))
                retry_backoff_ms =
                    static_cast<std::uint32_t>(std::max<std::int64_t>(0, types::as_int(iv)));
            iv = hash_lookup(sh, "max-concurrency");
            if (types::is_int(iv))
                max_concurrency =
                    static_cast<std::uint32_t>(std::max<std::int64_t>(1, types::as_int(iv)));
            iv = hash_lookup(sh, "timeout-ms");
            if (types::is_int(iv))
                timeout_ms =
                    static_cast<std::uint32_t>(std::max<std::int64_t>(0, types::as_int(iv)));
            auto bv = hash_lookup(sh, "watch-scope");
            if (types::is_bool(bv))
                watch_scope = types::as_bool(bv);
            bv = hash_lookup(sh, "stop-on-fail");
            if (types::is_bool(bv))
                stop_on_fail = types::as_bool(bv);
            bv = hash_lookup(sh, "stop-on-batch-fail");
            if (types::is_bool(bv))
                stop_on_fail = types::as_bool(bv);
            tasks_ev = hash_lookup(sh, "tasks");
            region_keys_ev = hash_lookup(sh, "region-keys");
            if (!types::is_vector(region_keys_ev))
                region_keys_ev = hash_lookup(sh, "region_keys");
            if (!types::is_vector(region_keys_ev))
                region_keys_ev = EvalValue{};
        }
        // AC2: project via compose_workflow_policy (#2539/#2756).
        // Issue #3495: to_parallel_policy / to_agent_policy reach
        // parallel_intend / watch_all; residual arm calls
        // apply_residual_reclaim_action (not observe-only hash).
        const auto w = aura::orch::compose_workflow_policy(
            batch, residual, max_retries, consecutive_fail_limit, retry_backoff_ms);
        const auto ap = aura::orch::to_agent_policy(w);
        const auto pp = aura::orch::to_parallel_policy(w);
        std::string status = "ok";
        // Issue #4878: carry parallel-intend's reason instead of
        // surfacing a bare "invalid" with no cause.
        std::string serialized_reason;
        bool stage_fail = false;
        bool stage_residual = false;
        if ((types::is_vector(tasks_ev) || types::is_pair(tasks_ev)) && intend) {
            std::vector<EvalValue> pargs;
            pargs.push_back(tasks_ev);
            pargs.push_back(push_str("max-concurrency"));
            pargs.push_back(make_int(static_cast<std::int64_t>(max_concurrency)));
            pargs.push_back(push_str("timeout-ms"));
            pargs.push_back(make_int(static_cast<std::int64_t>(timeout_ms)));
            pargs.push_back(push_str("max-retries"));
            pargs.push_back(make_int(static_cast<std::int64_t>(pp.max_retries)));
            // Issue #4401: parallel-intend treats any :max-retries
            // int as RetryN and overwrites an earlier
            // :failure-policy. Stage policy is last so
            // fail-fast is not rewritten to RetryN.
            // Issue #4878: forward the stage's region-keys so a
            // multi-task stage can run under the production default.
            // Keep failure-policy last (#4401).
            if (types::is_vector(region_keys_ev)) {
                pargs.push_back(push_str("region-keys"));
                pargs.push_back(region_keys_ev);
            }
            pargs.push_back(push_str("failure-policy"));
            pargs.push_back(push_str(aura::orch::failure_policy_name(w.batch_policy)));
            auto par = (*intend)(std::span<const EvalValue>(pargs));
            auto stv = hash_lookup(par, "status");
            if (types::is_string(stv))
                status = heap_str_from(ev.string_heap_, stv);
            auto reason_ev = hash_lookup(par, "serialized-reason");
            if (types::is_string(reason_ev))
                serialized_reason = heap_str_from(ev.string_heap_, reason_ev);
        }
        if (status != "ok")
            stage_fail = true;
        bool scope_residual = false;
        if (watch_scope) {
            auto wres = wf_scope.watch_all(0, ap);
            scope_residual = wres.stalled > 0;
        }
        if (stage_fail || scope_residual) {
            aura::orch::note_workflow_residual_reclaim_under_policy(w);
            residual_action = aura::orch::apply_residual_reclaim_action(wf_scope, w);
            stage_residual = true;
            residual_observed = true;
        }
        if (stage_fail) {
            ++stages_failed;
            aura::orch::g_orch_module_stats.workflow_stage_fail_total.fetch_add(
                1, std::memory_order_relaxed);
        } else {
            ++stages_ok;
        }
        std::vector<std::pair<std::string, EvalValue>> skv = {
            {"index", make_int(static_cast<std::int64_t>(i))},
            {"ok", make_bool(!stage_fail)},
            {"status", push_str(status.c_str())},
            {"serialized-reason", push_str(serialized_reason.c_str())},
            {"region-keys-supplied", make_bool(types::is_vector(region_keys_ev))},
            {"failure-policy", push_str(aura::orch::failure_policy_name(w.batch_policy))},
            {"watch-scope", make_bool(watch_scope)},
            {"stop-on-fail", make_bool(stop_on_fail)},
            {"residual-observed", make_bool(stage_residual)},
            {"schema-2974", make_int(aura::orch::kWorkflowRunIssue)},
            {"schema-aura-orch-k-workflow-run", make_int(aura::orch::kWorkflowRunIssue)},
        };
        stage_out.push_back(build_orch_hash(skv));
        if (stage_fail && stop_on_fail) {
            stopped_at = static_cast<std::uint32_t>(i + 1);
            break;
        }
    }
    // Issue #4444: same retire as supervise-batch. Outer ok stays
    // stages_failed == 0. Do not use wf_scope after this call.
    wf_root.retire_idle_ephemeral_child(&wf_scope);
    auto svidx = ev.vector_heap_.size();
    ev.vector_heap_.emplace_back(stage_out.begin(), stage_out.end());
    auto residual_ev = push_str(aura::orch::residual_preference_name(residual));
    auto residual_action_ev = push_str(residual_action);
    std::vector<std::pair<std::string, EvalValue>> kv = {
        // Issue #4401: stages-failed counts every status != "ok".
        {"ok", make_bool(stages_failed == 0)},
        {"stages", make_vector(svidx)},
        {"stages-ok", make_int(static_cast<std::int64_t>(stages_ok))},
        {"stages-failed", make_int(static_cast<std::int64_t>(stages_failed))},
        {"stopped-at", make_int(static_cast<std::int64_t>(stopped_at))},
        {"residual-observed", make_bool(residual_observed)},
        {"residual", residual_ev},
        {"residual-action", residual_action_ev},
        {"schema", make_int(aura::orch::kWorkflowRunIssue)},
        {"schema-2974", make_int(aura::orch::kWorkflowRunIssue)},
        {"schema-aura-orch-k-workflow-run", make_int(aura::orch::kWorkflowRunIssue)},
        {"issue-2974", make_int(aura::orch::kWorkflowRunIssue)},
        {"signature-aura-orch-k-workflow-run", make_int(aura::orch::kWorkflowRunIssue)},
        {"schema-2852", make_int(aura::orch::kWorkflowApplySugarIssue)},
        {"schema-aura-orch-k-workflow-apply-sugar", make_int(aura::orch::kWorkflowApplySugarIssue)},
        {"schema-2756", make_int(aura::orch::kWorkflowFailurePolicyIssue)},
        {"schema-aura-orch-k-workflow-failure-policy",
         make_int(aura::orch::kWorkflowFailurePolicyIssue)},
    };
    return build_orch_hash(kv);
}
// Issue #5033: query:orch-module-stats dashboard.
template <typename AddFn>
void RegSplitParts::register_orch_stats_primitives(Evaluator& ev, AddFn& add) {
    ObservabilityPrims::register_stats_impl(
        "query:orch-module-stats", [&ev](const auto&) -> EvalValue {
            std::uint64_t spawned = 0, joined = 0, sends = 0, recvs = 0, failures = 0, batches = 0;
            aura::orch::snapshot_orch_stats(spawned, joined, sends, recvs, failures, batches);
            std::uint64_t stable_ref_refresh = 0, steal_prov = 0, linear_prev = 0;
            aura::orch::snapshot_orch_provenance_stats(stable_ref_refresh, steal_prov, linear_prev);
            auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics());
            // Prefer process-wide orch counters; also surface CompilerMetrics
            // when evaluator resume/join closed loop advanced them (#1879).
            const auto cm_stable =
                m ? m->orch_stable_ref_auto_refresh_total.load(std::memory_order_relaxed) : 0;
            const auto cm_steal =
                m ? m->orch_fiber_steal_provenance_enforced_total.load(std::memory_order_relaxed)
                  : 0;
            const auto cm_lin =
                m ? m->orch_linear_violation_prevented_total.load(std::memory_order_relaxed) : 0;
            // Issue #3733: same overflow contract as security-posture
            // (#3282): query_hash_capacity_for + insert_kv_checked +
            // query_hash_finish (hash-overflow=1, never silent drop).
            // Live ~390 insert_kv + hot-scope extras + 8 headroom.
            // Issue #3882: CI fails when live + 8 > planned.
            // planned=256 → cap 512 already dropped tail sentinels
            // (#3208/#3220/#3250); raise when appending. Soft/Off extra
            // cost is one force-cap load. No second metrics bus.
            constexpr std::size_t kOrchModuleStatsPlannedKeys = 576;
            auto* ht = FlatHashTable::create(query_hash_capacity_for(kOrchModuleStatsPlannedKeys));
            if (!ht)
                return make_void();
            bool overflowed = false;
            auto insert_kv = [&](const char* k_str, std::int64_t v) {
                if (!insert_kv_checked(ht, ev.string_heap_, k_str, v))
                    overflowed = true;
            };
            auto& os = aura::orch::g_orch_module_stats;
            insert_kv("agents-spawned", static_cast<std::int64_t>(spawned));
            insert_kv("agents-joined", static_cast<std::int64_t>(joined));
            insert_kv("agents-send", static_cast<std::int64_t>(sends));
            insert_kv("agents-recv", static_cast<std::int64_t>(recvs));
            insert_kv("spawn-failures", static_cast<std::int64_t>(failures));
            insert_kv("parallel-batches", static_cast<std::int64_t>(batches));
            insert_kv("phase", static_cast<std::int64_t>(aura::orch::kOrchModulePhase));
            insert_kv("schema", kLiteralFB);
            RegSplitParts::orch_module_stats_part1(
                ev, os, insert_kv, spawned, joined, sends, recvs, failures, batches,
                stable_ref_refresh, steal_prov, linear_prev, cm_stable, cm_steal, cm_lin);
            RegSplitParts::orch_module_stats_part2(
                ev, os, insert_kv, spawned, joined, sends, recvs, failures, batches,
                stable_ref_refresh, steal_prov, linear_prev, cm_stable, cm_steal, cm_lin);
            RegSplitParts::orch_module_stats_part3(
                ev, os, insert_kv, spawned, joined, sends, recvs, failures, batches,
                stable_ref_refresh, steal_prov, linear_prev, cm_stable, cm_steal, cm_lin);
            RegSplitParts::orch_module_stats_part4(
                ev, os, insert_kv, spawned, joined, sends, recvs, failures, batches,
                stable_ref_refresh, steal_prov, linear_prev, cm_stable, cm_steal, cm_lin);
            return query_hash_finish(ht, ev.string_heap_, overflowed, ev);
        });
}
// Issue #5033: query:orch-module-stats insert phase 1 (#1879-#3015).
template <typename Os, typename Kv>
void RegSplitParts::orch_module_stats_part1(
    Evaluator& ev, Os& os, Kv& insert_kv, std::uint64_t spawned, std::uint64_t joined,
    std::uint64_t sends, std::uint64_t recvs, std::uint64_t failures, std::uint64_t batches,
    std::uint64_t stable_ref_refresh, std::uint64_t steal_prov, std::uint64_t linear_prev,
    std::uint64_t cm_stable, std::uint64_t cm_steal, std::uint64_t cm_lin) {
    // Issue #1879: StableNodeRef provenance + linear on orch paths.
    insert_kv("stable-ref-auto-refresh-total",
              static_cast<std::int64_t>(std::max(stable_ref_refresh, cm_stable)));
    insert_kv("fiber-steal-provenance-enforced-total",
              static_cast<std::int64_t>(std::max(steal_prov, cm_steal)));
    insert_kv("linear-violation-prevented-total",
              static_cast<std::int64_t>(std::max(linear_prev, cm_lin)));
    (insert_kv("schema-1879", kLiteralEC),
     insert_kv("schema-linear-violation-prevented-total-compat", kLiteralEC));
    insert_kv("provenance-mandate-wired", 1);
    // Issue #1880: ResourceQuota orch rejects (mirror process quota).
    insert_kv(
        "resource-quota-rejects-total",
        static_cast<std::int64_t>(os.resource_quota_rejects_total.load(std::memory_order_relaxed)));
    insert_kv("agent-body-try-acquire-rejects",
              static_cast<std::int64_t>(
                  os.agent_body_try_acquire_rejects_total.load(std::memory_order_relaxed)));
    insert_kv("agent-body-try-acquire-ok",
              static_cast<std::int64_t>(
                  os.agent_body_try_acquire_ok_total.load(std::memory_order_relaxed)));
    (insert_kv("schema-1880", kLiteralFC), insert_kv("schema-marker-compat-a", kLiteralFC));
    // Issue #3014: per-handle body try_acquire reject (join hash).
    (insert_kv("schema-3014", kLiteralNB),
     insert_kv("schema-body-acquire-rejected-compat", kLiteralNB));
    (insert_kv("issue-3014", kLiteralNB),
     insert_kv("signature-body-acquire-rejected-compat", kLiteralNB));
    insert_kv("body-acquire-rejected-wired", 1);
    // Issue #3015: production AgentScope bp_scope_id inherit.
    (insert_kv("schema-3015", kLiteralGC),
     insert_kv("schema-body-acquire-rejected-wired-compat", kLiteralGC));
    (insert_kv("issue-3015", kLiteralGC),
     insert_kv("signature-body-acquire-rejected-wired-compat", kLiteralGC));
    insert_kv("bp-scope-inherit-wired", 1);
    insert_kv("spawn-bp-scope-inherited-total",
              static_cast<std::int64_t>(
                  os.spawn_bp_scope_inherited_total.load(std::memory_order_relaxed)));
    insert_kv("spawn-bp-process-bucket-used-total",
              static_cast<std::int64_t>(
                  os.spawn_bp_process_bucket_used_total.load(std::memory_order_relaxed)));
    // Issue #2118: soft mutation-boundary registration (fiber agent body).
    insert_kv("orch_agent_boundary_entered_total",
              static_cast<std::int64_t>(
                  os.orch_agent_boundary_entered_total.load(std::memory_order_relaxed)));
    insert_kv("orch-agent-boundary-entered-total",
              static_cast<std::int64_t>(
                  os.orch_agent_boundary_entered_total.load(std::memory_order_relaxed)));
    insert_kv("orch_agent_steal_skipped_boundary_total",
              static_cast<std::int64_t>(
                  os.orch_agent_steal_skipped_boundary_total.load(std::memory_order_relaxed)));
    insert_kv("orch-agent-steal-skipped-boundary-total",
              static_cast<std::int64_t>(
                  os.orch_agent_steal_skipped_boundary_total.load(std::memory_order_relaxed)));
    insert_kv("orch-agent-boundary-skip-pure-total",
              static_cast<std::int64_t>(
                  os.orch_agent_boundary_skip_pure_total.load(std::memory_order_relaxed)));
    insert_kv("orch-agent-soft-boundary-wired", 1);
    (insert_kv("schema-2118", kLiteralHC),
     insert_kv("schema-orch-agent-soft-boundary-wired-compat", kLiteralHC));
    (insert_kv("issue-2118", kLiteralHC),
     insert_kv("signature-orch-agent-soft-boundary-wired-compat", kLiteralHC));
    // Issue #2163: parallel-intend :pure #t metrics.
    insert_kv(
        "pure-parallel-batches-total",
        static_cast<std::int64_t>(os.pure_parallel_batches_total.load(std::memory_order_relaxed)));
    insert_kv(
        "pure-parallel-tasks-total",
        static_cast<std::int64_t>(os.pure_parallel_tasks_total.load(std::memory_order_relaxed)));
    insert_kv(
        "pure-contract-violated-total",
        static_cast<std::int64_t>(os.pure_contract_violated_total.load(std::memory_order_relaxed)));
    insert_kv(
        "pure-fallback-locked-total",
        static_cast<std::int64_t>(os.pure_fallback_locked_total.load(std::memory_order_relaxed)));
    (insert_kv("schema-2163", kLiteralZA), insert_kv("schema-schema-compat-o", kLiteralZA));
    (insert_kv("issue-2163", kLiteralZA),
     insert_kv("signature-pure-fallback-locked-total-compat", kLiteralZA));
    // Issue #2746: parallel-intend region concurrent (#2724 integration).
    insert_kv(
        "parallel-region-concurrent-batches-total",
        static_cast<std::int64_t>(
            aura::serve::parallel_orch::g_parallel_orch_stats.region_concurrent_batches_total.load(
                std::memory_order_relaxed)));
    insert_kv("parallel-region-keys-supplied-total",
              static_cast<std::int64_t>(
                  aura::serve::parallel_orch::g_parallel_orch_stats.region_keys_supplied_total.load(
                      std::memory_order_relaxed)));
    (insert_kv("schema-2746", kLiteralCB), insert_kv("schema-schema-compat-aa", kLiteralCB));
    (insert_kv("issue-2746", kLiteralCB),
     insert_kv("signature-parallel-region-keys-supplied-total-compat", kLiteralCB));
    // Issue #3243: production missing-keys Serialized observe.
    insert_kv("parallel-region-key-missing-serialized-total",
              static_cast<std::int64_t>(
                  aura::serve::parallel_orch::g_parallel_orch_stats
                      .region_key_missing_serialized_total.load(std::memory_order_relaxed)));
    (insert_kv("schema-3243", aura::serve::parallel_orch::kParallelRegionKeyMissingIssue),
     insert_kv("schema-aura-serve-parallel-orch-k-parallel-region-key-missing",
               aura::serve::parallel_orch::kParallelRegionKeyMissingIssue));
    (insert_kv("issue-3243", aura::serve::parallel_orch::kParallelRegionKeyMissingIssue),
     insert_kv("signature-aura-serve-parallel-orch-k-parallel-region-key-missing",
               aura::serve::parallel_orch::kParallelRegionKeyMissingIssue));
    // Issue #2589: unify parallel_intend residual/reclaim into the
    // orch-module-stats facade so agents/dashboards query one
    // surface for cancel-storm health. Source of truth stays
    // ParallelOrchStats (src/serve/parallel_orch.h) — facade is
    // a live read, no double-bookkeeping. Issue #2227 hard-reclaim
    // protocol shared by orch + parallel; facade mirrors the
    // parallel-side residual/reclaim/drain-us atomics so a single
    // query returns the unified cancel-storm signal.
    insert_kv("parallel-join-drain-residual-total",
              static_cast<std::int64_t>(
                  aura::serve::parallel_orch::g_parallel_orch_stats.join_drain_residual_total.load(
                      std::memory_order_relaxed)));
    insert_kv("parallel-join-drain-residual-reclaim-total",
              static_cast<std::int64_t>(
                  aura::serve::parallel_orch::g_parallel_orch_stats
                      .join_drain_residual_reclaim_total.load(std::memory_order_relaxed)));
    insert_kv("parallel-join-drain-us-total",
              static_cast<std::int64_t>(
                  aura::serve::parallel_orch::g_parallel_orch_stats.join_drain_us_total.load(
                      std::memory_order_relaxed)));
    // Wired sentinel + source marker so dashboards can detect
    // the facade and confirm source of truth is ParallelOrchStats
    // (no mirror atomics on OrchModuleStats side).
    insert_kv("parallel-join-drain-source", static_cast<std::int64_t>(0));
    insert_kv("orch-obs-facade-unified-2589", 1);
    (insert_kv("schema-2589", kLiteralIC),
     insert_kv("schema-parallel-join-drain-source-compat", kLiteralIC));
    (insert_kv("issue-2589", kLiteralIC),
     insert_kv("signature-parallel-join-drain-source-compat", kLiteralIC));
    // Issue #1881: unified orch health (agent + mailbox + parallel mirrors).
    // New query:orch-*-stats names are frozen; fold into this hash instead.
    insert_kv("agents-active",
              static_cast<std::int64_t>(os.agents_active.load(std::memory_order_relaxed)));
    insert_kv("quota-rejects",
              static_cast<std::int64_t>(os.spawn_quota_rejects.load(std::memory_order_relaxed)));
    // Issue #2155: quota-reject no-leak surface for commercial storms.
    insert_kv(
        "spawn-quota-reject-no-leak",
        static_cast<std::int64_t>(os.spawn_quota_reject_no_leak.load(std::memory_order_relaxed)));
    insert_kv("spawn-quota-reject-no-leak-ok-total",
              static_cast<std::int64_t>(
                  os.spawn_quota_reject_no_leak_ok_total.load(std::memory_order_relaxed)));
    insert_kv("spawn-quota-reject-leak-detect-total",
              static_cast<std::int64_t>(
                  os.spawn_quota_reject_leak_detect_total.load(std::memory_order_relaxed)));
    (insert_kv("schema-2155", aura::orch::kSpawnQuotaNoLeakIssue),
     insert_kv("schema-aura-orch-k-spawn-quota-no-leak", aura::orch::kSpawnQuotaNoLeakIssue));
    (insert_kv("issue-2155", aura::orch::kSpawnQuotaNoLeakIssue),
     insert_kv("signature-aura-orch-k-spawn-quota-no-leak", aura::orch::kSpawnQuotaNoLeakIssue));
    insert_kv("spawn-quota-no-leak-wired", 1);
    insert_kv("send-backpressure", static_cast<std::int64_t>(
                                       os.send_backpressure_total.load(std::memory_order_relaxed)));
    // Issue #2228: mailbox-backpressure admission preflight
    // (process-wide BP event counter for the spawn soft-reject
    // gate; separated from send_backpressure_total so the
    // admit preflight doesn't conflate with cumulative sends).
    insert_kv("mailbox-bp-recent-total", static_cast<std::int64_t>(os.mailbox_bp_recent_total.load(
                                             std::memory_order_relaxed)));
    // Issue #2228: spawn admission-reject counter — bumped
    // every time spawn_agent_with_mailbox soft-rejects a new
    // agent because the process-wide BP condition is at/above
    // the configured admit threshold. Reserved memory stays
    // 0 (no leak per #2155 parity).
    insert_kv(
        "spawn-bp-admit-reject-total",
        static_cast<std::int64_t>(os.spawn_bp_admit_reject_total.load(std::memory_order_relaxed)));
    // Issue #2633: scope-local BP admit deny + map overflow (LRU
    // evict under #2778 still bumps overflow for dashboards).
    insert_kv("spawn-bp-admit-reject-scope-total",
              static_cast<std::int64_t>(
                  os.spawn_bp_admit_reject_scope_total.load(std::memory_order_relaxed)));
    insert_kv("spawn-bp-scope-overflow-total",
              static_cast<std::int64_t>(
                  os.spawn_bp_scope_overflow_total.load(std::memory_order_relaxed)));
    (insert_kv("schema-2633", aura::orch::kMailboxBpScopeGaugeIssue),
     insert_kv("schema-aura-orch-k-mailbox-bp-scope-gauge", aura::orch::kMailboxBpScopeGaugeIssue));
    (insert_kv("issue-2633", aura::orch::kMailboxBpScopeGaugeIssue),
     insert_kv("signature-aura-orch-k-mailbox-bp-scope-gauge",
               aura::orch::kMailboxBpScopeGaugeIssue));
    // Issue #2778: scope BP map lifecycle (erase/reset/LRU) — additive.
    insert_kv("scope-bp-map-size",
              static_cast<std::int64_t>(aura::orch::scope_bp_map_size_for_test()));
    (insert_kv("schema-2778", aura::orch::kMailboxBpScopeMapLifecycleIssue),
     insert_kv("schema-aura-orch-k-mailbox-bp-scope-map-lifecycle",
               aura::orch::kMailboxBpScopeMapLifecycleIssue));
    (insert_kv("issue-2778", aura::orch::kMailboxBpScopeMapLifecycleIssue),
     insert_kv("signature-aura-orch-k-mailbox-bp-scope-map-lifecycle",
               aura::orch::kMailboxBpScopeMapLifecycleIssue));
    insert_kv("scope-bp-map-lifecycle-wired", 1);
    // Issue #3337: production Scope dtor erase + no live-tenant
    // LRU-evict at cap. Additive; schema-2778/3127 keys unchanged.
    (insert_kv("schema-3337", aura::orch::kMailboxBpScopeOverflowTeardownIssue),
     insert_kv("schema-aura-orch-k-mailbox-bp-scope-overflow-teardown",
               aura::orch::kMailboxBpScopeOverflowTeardownIssue));
    (insert_kv("issue-3337", aura::orch::kMailboxBpScopeOverflowTeardownIssue),
     insert_kv("signature-aura-orch-k-mailbox-bp-scope-overflow-teardown",
               aura::orch::kMailboxBpScopeOverflowTeardownIssue));
    insert_kv("scope-bp-overflow-teardown-wired", 1);
    insert_kv("scope-bp-gauge-teardown-erase-total",
              static_cast<std::int64_t>(
                  os.scope_bp_gauge_teardown_erase_total.load(std::memory_order_relaxed)));
    // Issue #3804: overflow-cohort admit isolation (no shared
    // overflow.recent crosstalk). Keep spawn-bp-scope-overflow-*
    // keys; Agents distinguish via deny-detail
    // mailbox-bp-scope-overflow vs scope-local mailbox-bp.
    (insert_kv("schema-3804", aura::orch::kMailboxBpScopeOverflowCohortIssue),
     insert_kv("schema-aura-orch-k-mailbox-bp-scope-overflow-cohort",
               aura::orch::kMailboxBpScopeOverflowCohortIssue));
    (insert_kv("issue-3804", aura::orch::kMailboxBpScopeOverflowCohortIssue),
     insert_kv("signature-aura-orch-k-mailbox-bp-scope-overflow-cohort",
               aura::orch::kMailboxBpScopeOverflowCohortIssue));
    insert_kv("scope-bp-overflow-cohort-wired", 1);
    // Issue #3632: sender attribution sketch — additive bp-hot-sender
    // rows (top scopes by recent, each with its top sender slot).
    // Bounded (≤4 rows); existing keys unchanged (#3632 AC5).
    {
        const auto hot = aura::orch::snapshot_bp_hot_senders(4);
        insert_kv("bp-hot-sender-scopes", static_cast<std::int64_t>(hot.size()));
        for (std::size_t i = 0; i < hot.size(); ++i) {
            const auto& row = hot[i];
            insert_kv(("bp-hot-scope[" + std::to_string(i) + "]=" + row.scope_id).c_str(),
                      static_cast<std::int64_t>(row.recent));
            insert_kv(("bp-hot-sender[" + std::to_string(i) + "]").c_str(),
                      static_cast<std::int64_t>(row.top_sender_fiber[0]));
            insert_kv(("bp-hot-sender[" + std::to_string(i) + "-bp]").c_str(),
                      static_cast<std::int64_t>(row.top_sender_bp[0]));
        }
        (insert_kv("schema-3632", kLiteralJC),
         insert_kv("schema-bp-hot-sender-scopes-compat", kLiteralJC));
        (insert_kv("issue-3632", kLiteralJC),
         insert_kv("signature-bp-hot-sender-scopes-compat", kLiteralJC));
    }
    // Issue #2779: resume fence fail aggregate (#2677 triple fence)
    // facade on orch-module-stats so agents query one surface for
    // fail-closed resume signals. Source of truth is Fiber statics
    // (live read; no OrchModuleStats mirror atomics).
    insert_kv("resume-fence-fail-total",
              static_cast<std::int64_t>(aura::serve::Fiber::resume_fence_fail_total()));
    insert_kv("steal-snapshot-hard-fail-total",
              static_cast<std::int64_t>(aura::serve::Fiber::steal_snapshot_hard_fail_total()));
    insert_kv("steal-safety-ticket-mismatch-total",
              static_cast<std::int64_t>(aura::serve::Fiber::steal_safety_ticket_mismatch_total()));
    insert_kv("layout-stamp-resume-mismatch-total",
              static_cast<std::int64_t>(aura::serve::Fiber::layout_stamp_resume_mismatch_total()));
    insert_kv("resume-fence-fail-wired", 1);
    (insert_kv("schema-2779", aura::serve::kResumeFenceFailAggregateIssue),
     insert_kv("schema-aura-serve-k-resume-fence-fail-aggregate",
               aura::serve::kResumeFenceFailAggregateIssue));
    (insert_kv("issue-2779", aura::serve::kResumeFenceFailAggregateIssue),
     insert_kv("signature-aura-serve-k-resume-fence-fail-aggregate",
               aura::serve::kResumeFenceFailAggregateIssue));
    // Issue #2780: scope BP decay race fix wired sentinel (note +
    // decay serialize under g_scope_bp_map_mtx; skip active last_event).
    (insert_kv("schema-2780", aura::orch::kMailboxBpScopeDecayRaceIssue),
     insert_kv("schema-aura-orch-k-mailbox-bp-scope-decay-race",
               aura::orch::kMailboxBpScopeDecayRaceIssue));
    (insert_kv("issue-2780", aura::orch::kMailboxBpScopeDecayRaceIssue),
     insert_kv("signature-aura-orch-k-mailbox-bp-scope-decay-race",
               aura::orch::kMailboxBpScopeDecayRaceIssue));
    insert_kv("scope-bp-decay-race-wired", 1);
    // Issue #2228: schema lineage (preserved by #2398).
    (insert_kv("schema-2228", aura::orch::kMailboxBpAdmitIssue),
     insert_kv("schema-aura-orch-k-mailbox-bp-admit", aura::orch::kMailboxBpAdmitIssue));
    (insert_kv("issue-2228", aura::orch::kMailboxBpAdmitIssue),
     insert_kv("signature-aura-orch-k-mailbox-bp-admit", aura::orch::kMailboxBpAdmitIssue));
    // Issue #2398: quiet-period window for mailbox_bp_recent_total
}
// Issue #5033: query:orch-module-stats insert phase 2.
template <typename Os, typename Kv>
void RegSplitParts::orch_module_stats_part2(
    Evaluator& ev, Os& os, Kv& insert_kv, std::uint64_t spawned, std::uint64_t joined,
    std::uint64_t sends, std::uint64_t recvs, std::uint64_t failures, std::uint64_t batches,
    std::uint64_t stable_ref_refresh, std::uint64_t steal_prov, std::uint64_t linear_prev,
    std::uint64_t cm_stable, std::uint64_t cm_steal, std::uint64_t cm_lin) {
    // so BP admit recovers after storms without process restart.
    // Additive keys; #2228 residual keys intact. threshold=0 skips
    // decay work on the admit path (zero cost when gate off).
    insert_kv("mailbox-bp-window-ms",
              static_cast<std::int64_t>(aura::orch::resolve_mailbox_bp_window_ms()));
    insert_kv("mailbox-bp-admit-threshold",
              static_cast<std::int64_t>(aura::orch::resolve_mailbox_bp_admit_threshold()));
    // Issue #2535: production default threshold (compile-time constant)
    // so Agents can distinguish env override vs default-on mild gate.
    insert_kv("mailbox-bp-admit-threshold-default",
              static_cast<std::int64_t>(aura::orch::kMailboxBpAdmitThresholdDefault));
    (insert_kv("schema-2535", aura::orch::kMailboxBpAdmitDefaultOnIssue),
     insert_kv("schema-aura-orch-k-mailbox-bp-admit-default-on",
               aura::orch::kMailboxBpAdmitDefaultOnIssue));
    (insert_kv("issue-2535", aura::orch::kMailboxBpAdmitDefaultOnIssue),
     insert_kv("signature-aura-orch-k-mailbox-bp-admit-default-on",
               aura::orch::kMailboxBpAdmitDefaultOnIssue));
    insert_kv("mailbox-bp-admit-default-on-wired", 1);
    (insert_kv("schema-2398", aura::orch::kMailboxBpRecentWindowIssue),
     insert_kv("schema-aura-orch-k-mailbox-bp-recent-window",
               aura::orch::kMailboxBpRecentWindowIssue));
    (insert_kv("issue-2398", aura::orch::kMailboxBpRecentWindowIssue),
     insert_kv("signature-aura-orch-k-mailbox-bp-recent-window",
               aura::orch::kMailboxBpRecentWindowIssue));
    insert_kv("mailbox-bp-decay-wired", 1);
    (insert_kv("schema-3566", aura::orch::kMailboxBpScopeNoteDecayIssue),
     insert_kv("schema-aura-orch-k-mailbox-bp-scope-note-decay",
               aura::orch::kMailboxBpScopeNoteDecayIssue));
    (insert_kv("issue-3566", aura::orch::kMailboxBpScopeNoteDecayIssue),
     insert_kv("signature-aura-orch-k-mailbox-bp-scope-note-decay",
               aura::orch::kMailboxBpScopeNoteDecayIssue));
    // Issue #2399: AgentScope concurrent misuse detection (metric path;
    // optional AURA_AGENT_SCOPE_CONCURRENT_ABORT=1 hard abort). Additive.
    insert_kv("agent-scope-concurrent-misuse-total",
              static_cast<std::int64_t>(
                  os.agent_scope_concurrent_misuse_total.load(std::memory_order_relaxed)));
    (insert_kv("schema-2399", aura::orch::kAgentScopeConcurrentMisuseIssue),
     insert_kv("schema-aura-orch-k-agent-scope-concurrent-misuse",
               aura::orch::kAgentScopeConcurrentMisuseIssue));
    (insert_kv("issue-2399", aura::orch::kAgentScopeConcurrentMisuseIssue),
     insert_kv("signature-aura-orch-k-agent-scope-concurrent-misuse",
               aura::orch::kAgentScopeConcurrentMisuseIssue));
    insert_kv("agent-scope-concurrent-detect-wired", 1);
    // Issue #2976: opt-in MutexGuarded enter counter. Additive —
    // SingleOwner misuse keys above unchanged (AC1 / AC4).
    insert_kv("agent-scope-mutex-guarded-enter-total",
              static_cast<std::int64_t>(
                  os.agent_scope_mutex_guarded_enter_total.load(std::memory_order_relaxed)));
    (insert_kv("schema-2976", aura::orch::kAgentScopeConcurrencyIssue),
     insert_kv("schema-aura-orch-k-agent-scope-concurrency",
               aura::orch::kAgentScopeConcurrencyIssue));
    (insert_kv("issue-2976", aura::orch::kAgentScopeConcurrencyIssue),
     insert_kv("signature-aura-orch-k-agent-scope-concurrency",
               aura::orch::kAgentScopeConcurrencyIssue));
    insert_kv("agent-scope-concurrency-wired", 1);
    // Issue #2946: production concurrent hard deny face.
    insert_kv("agent-scope-concurrent-hard-deny-total",
              static_cast<std::int64_t>(
                  os.agent_scope_concurrent_hard_deny_total.load(std::memory_order_relaxed)));
    (insert_kv("schema-2946", aura::orch::kAgentScopeConcurrentHardDenyIssue),
     insert_kv("schema-aura-orch-k-agent-scope-concurrent-hard-deny",
               aura::orch::kAgentScopeConcurrentHardDenyIssue));
    (insert_kv("issue-2946", aura::orch::kAgentScopeConcurrentHardDenyIssue),
     insert_kv("signature-aura-orch-k-agent-scope-concurrent-hard-deny",
               aura::orch::kAgentScopeConcurrentHardDenyIssue));
    insert_kv("agent-scope-concurrent-hard-deny-wired", 1);
    // Issue #2777: directory_snapshot concurrent enter (read-path
    // residual of #2399). Additive; distinct from misuse_total.
    insert_kv("directory-snapshot-concurrent-total",
              static_cast<std::int64_t>(
                  os.directory_snapshot_concurrent_total.load(std::memory_order_relaxed)));
    (insert_kv("schema-2777", aura::orch::kAgentScopeReadGuardIssue),
     insert_kv("schema-aura-orch-k-agent-scope-read-guard", aura::orch::kAgentScopeReadGuardIssue));
    (insert_kv("issue-2777", aura::orch::kAgentScopeReadGuardIssue),
     insert_kv("signature-aura-orch-k-agent-scope-read-guard",
               aura::orch::kAgentScopeReadGuardIssue));
    insert_kv("agent-scope-read-guard-wired", 1);
    // Issue #2781: hierarchy cancel_all unlocked child walk
    // (no per-child ScopeEnterGuard false-positive misuse).
    insert_kv("agent-scope-hierarchy-cancel-total",
              static_cast<std::int64_t>(
                  os.agent_scope_hierarchy_cancel_total.load(std::memory_order_relaxed)));
    (insert_kv("schema-2781", aura::orch::kAgentScopeHierarchyCancelIssue),
     insert_kv("schema-aura-orch-k-agent-scope-hierarchy-cancel",
               aura::orch::kAgentScopeHierarchyCancelIssue));
    (insert_kv("issue-2781", aura::orch::kAgentScopeHierarchyCancelIssue),
     insert_kv("signature-aura-orch-k-agent-scope-hierarchy-cancel",
               aura::orch::kAgentScopeHierarchyCancelIssue));
    insert_kv("agent-scope-hierarchy-cancel-wired", 1);
    // Issue #2782: AgentScope Scheduler lifetime (observer + fail-closed).
    insert_kv("agent-scope-scheduler-invalidated-total",
              static_cast<std::int64_t>(
                  os.agent_scope_scheduler_invalidated_total.load(std::memory_order_relaxed)));
    insert_kv("agent-scope-scheduler-dangling-total",
              static_cast<std::int64_t>(
                  os.agent_scope_scheduler_dangling_total.load(std::memory_order_relaxed)));
    (insert_kv("schema-2782", aura::orch::kAgentScopeSchedulerLifetimeIssue),
     insert_kv("schema-aura-orch-k-agent-scope-scheduler-lifetime",
               aura::orch::kAgentScopeSchedulerLifetimeIssue));
    (insert_kv("issue-2782", aura::orch::kAgentScopeSchedulerLifetimeIssue),
     insert_kv("signature-aura-orch-k-agent-scope-scheduler-lifetime",
               aura::orch::kAgentScopeSchedulerLifetimeIssue));
    insert_kv("agent-scope-scheduler-lifetime-wired", 1);
    // Issue #2231 / #2401 / #2538: agent-ask + agent-reply metrics (additive).
    insert_kv("agent-ask-total",
              static_cast<std::int64_t>(os.agent_ask_total.load(std::memory_order_relaxed)));
    insert_kv("agent-ask-timeout-total", static_cast<std::int64_t>(os.agent_ask_timeout_total.load(
                                             std::memory_order_relaxed)));
    insert_kv("agent-reply-total",
              static_cast<std::int64_t>(os.agent_reply_total.load(std::memory_order_relaxed)));
    insert_kv("agent-reply-fail-total",
              static_cast<std::int64_t>(os.agent_reply_fail_total.load(std::memory_order_relaxed)));
    // Issue #2538: typed correlation (MailKind + correlation_id).
    insert_kv(
        "agent-ask-typed-match-total",
        static_cast<std::int64_t>(os.agent_ask_typed_match_total.load(std::memory_order_relaxed)));
    insert_kv("agent-reply-typed-total", static_cast<std::int64_t>(os.agent_reply_typed_total.load(
                                             std::memory_order_relaxed)));
    (insert_kv("schema-2231", aura::orch::kAgentAskIssue),
     insert_kv("schema-aura-orch-k-agent-ask", aura::orch::kAgentAskIssue));
    (insert_kv("issue-2231", aura::orch::kAgentAskIssue),
     insert_kv("signature-aura-orch-k-agent-ask", aura::orch::kAgentAskIssue));
    (insert_kv("schema-2401", aura::orch::kAgentReplyIssue),
     insert_kv("schema-aura-orch-k-agent-reply", aura::orch::kAgentReplyIssue));
    (insert_kv("issue-2401", aura::orch::kAgentReplyIssue),
     insert_kv("signature-aura-orch-k-agent-reply", aura::orch::kAgentReplyIssue));
    (insert_kv("schema-2538", aura::orch::kAgentAskTypedCorrIssue),
     insert_kv("schema-aura-orch-k-agent-ask-typed-corr", aura::orch::kAgentAskTypedCorrIssue));
    (insert_kv("issue-2538", aura::orch::kAgentAskTypedCorrIssue),
     insert_kv("signature-aura-orch-k-agent-ask-typed-corr", aura::orch::kAgentAskTypedCorrIssue));
    insert_kv("agent-ask-typed-corr-wired", 1);
    insert_kv("agent-reply-wired", 1);
    insert_kv("send-closed",
              static_cast<std::int64_t>(os.send_closed_total.load(std::memory_order_relaxed)));
    // Issue #2848: language-path auto handoff_ref metrics (additive;
    // #2663 / #2632 handoff_reject counters preserved on mailbox).
    insert_kv("agent-send-auto-handoff-total",
              static_cast<std::int64_t>(
                  os.agent_send_auto_handoff_total.load(std::memory_order_relaxed)));
    insert_kv("agent-send-handoff-fail-total",
              static_cast<std::int64_t>(
                  os.agent_send_handoff_fail_total.load(std::memory_order_relaxed)));
    (insert_kv("schema-2848", aura::orch::kAgentSendAutoHandoffIssue),
     insert_kv("schema-aura-orch-k-agent-send-auto-handoff",
               aura::orch::kAgentSendAutoHandoffIssue));
    (insert_kv("issue-2848", aura::orch::kAgentSendAutoHandoffIssue),
     insert_kv("signature-aura-orch-k-agent-send-auto-handoff",
               aura::orch::kAgentSendAutoHandoffIssue));
    insert_kv("agent-send-auto-handoff-wired", 1);
    // Issue #2884: C++ helper agent_send_safe unifies the contract
    // split between (a) the Aura prim (orch:agent-send, #2848) and
    // (b) raw C++ agent_send / mailbox->push callers. Mirrors the
    // #2848 auto handoff_ref flow but with typed PushStatus::
    // HandoffRequired failure distinct from mailbox-Closed
    // (never silent Closed conflation per AC1). Counters additive
    // to #2848's language-path metrics; Soft regression green
    // per AC5.
    {
        using aura::orch::kAgentSendAutoHandoffIssue;
        (insert_kv("schema-2884", kLiteralKC),
         insert_kv("schema-agent-send-auto-handoff-wired-compat", kLiteralKC));
        (insert_kv("issue-2884", kLiteralKC),
         insert_kv("signature-agent-send-auto-handoff-wired-compat", kLiteralKC));
        insert_kv("agent-send-safe-wired", 1);
        insert_kv("agent-send-safe-total", static_cast<std::int64_t>(os.agent_send_safe_total.load(
                                               std::memory_order_relaxed)));
        insert_kv("agent-send-safe-handoff-required-total",
                  static_cast<std::int64_t>(
                      os.agent_send_safe_handoff_required_total.load(std::memory_order_relaxed)));
    }
    // Issue #3013: raw agent_send unstamped held_ref → HandoffRequired
    // (same typed fail as agent_send_safe). Reuses existing
    // agent_send_safe_handoff_required_total / handoff_fail counters.
    {
        (insert_kv("schema-3013", kLiteralLC),
         insert_kv("schema-agent-send-safe-handoff-required-total-compat", kLiteralLC));
        (insert_kv("issue-3013", kLiteralLC),
         insert_kv("signature-agent-send-safe-handoff-required-total-compat", kLiteralLC));
        insert_kv("agent-send-handoff-required-wired", 1);
    }
    // Issue #3212: mailbox->push / broadcast_fanout unstamped
    // held_ref aligned to HandoffRequired (same typed fail).
    {
        (insert_kv("schema-3212", kLiteralMC),
         insert_kv("schema-agent-send-handoff-required-wired-compat", kLiteralMC));
        (insert_kv("issue-3212", kLiteralMC),
         insert_kv("signature-agent-send-handoff-required-wired-compat", kLiteralMC));
        insert_kv("mailbox-handoff-required-wired", 1);
    }
    // Issue #3336: production C++ send preference — agent_send_safe
    // or `// orch-raw-send-ok`. Additive; schema-3013/3212 unchanged.
    {
        (insert_kv("schema-3336", aura::orch::kAgentSendSafePreferenceIssue),
         insert_kv("schema-aura-orch-k-agent-send-safe-preference",
                   aura::orch::kAgentSendSafePreferenceIssue));
        (insert_kv("issue-3336", aura::orch::kAgentSendSafePreferenceIssue),
         insert_kv("signature-aura-orch-k-agent-send-safe-preference",
                   aura::orch::kAgentSendSafePreferenceIssue));
        insert_kv("agent-send-safe-preference-wired", 1);
        insert_kv("agent-send-raw-held-ref-total",
                  static_cast<std::int64_t>(
                      os.agent_send_raw_held_ref_total.load(std::memory_order_relaxed)));
    }
    insert_kv("recv-empty",
              static_cast<std::int64_t>(os.recv_empty_total.load(std::memory_order_relaxed)));
    insert_kv("join-ok",
              static_cast<std::int64_t>(os.join_ok_total.load(std::memory_order_relaxed)));
    insert_kv("join-fail",
              static_cast<std::int64_t>(os.join_fail_total.load(std::memory_order_relaxed)));
    insert_kv("join-wait-us-total",
              static_cast<std::int64_t>(os.join_wait_us_total.load(std::memory_order_relaxed)));
    const auto jn = os.join_ok_total.load(std::memory_order_relaxed) +
                    os.join_fail_total.load(std::memory_order_relaxed);
    insert_kv("avg-join-us", jn > 0
                                 ? static_cast<std::int64_t>(
                                       os.join_wait_us_total.load(std::memory_order_relaxed) / jn)
                                 : 0);
    // Mailbox submodule (prefix mailbox-*)
    using namespace aura::serve::mf_mailbox;
    std::uint64_t mp = 0, mo = 0, mbc = 0, mbp = 0, ma = 0, mph = 0, mw = 0, mt = 0, mlc = 0,
                  mlv = 0, mfbp = 0;
    MultiFiberMailbox::snapshot_global_full(mp, mo, mbc, mbp, ma, mph, mw, mt, mlc, mlv, &mfbp);
    insert_kv("mailbox-pushes", static_cast<std::int64_t>(mp));
    insert_kv("mailbox-pops", static_cast<std::int64_t>(mo));
    insert_kv("mailbox-backpressure-rejects", static_cast<std::int64_t>(mbp));
    // Issue #2010: fanout BP alias (also mirrored into send-backpressure via hook).
    insert_kv("mailbox-fanout-backpressure-rejects", static_cast<std::int64_t>(mfbp));
    insert_kv("mailbox-priority-high", static_cast<std::int64_t>(mph));
    insert_kv("mailbox-recv-waits", static_cast<std::int64_t>(mw));
    insert_kv("mailbox-linear-violations", static_cast<std::int64_t>(mlv));
    (insert_kv("schema-2010", kLiteralNC),
     insert_kv("schema-mailbox-linear-violations-compat", kLiteralNC));
    // Parallel submodule (prefix parallel-*)
    using namespace aura::serve::parallel_orch;
    std::uint64_t pb = 0, ps = 0, pj = 0, pok = 0, perr = 0, pff = 0, pto = 0, pmb = 0, pqr = 0,
                  pinv = 0, pbok = 0, pbpart = 0, pjw = 0, pel = 0;
    snapshot_global_ext(pb, ps, pj, pok, perr, pff, pto, pmb, pqr, pinv, pbok, pbpart, pjw, pel);
    insert_kv("parallel-batches-total", static_cast<std::int64_t>(pb));
    insert_kv("parallel-tasks-ok", static_cast<std::int64_t>(pok));
    insert_kv("parallel-tasks-err", static_cast<std::int64_t>(perr));
    insert_kv("parallel-fail-fast", static_cast<std::int64_t>(pff));
    insert_kv("parallel-timeouts", static_cast<std::int64_t>(pto));
    insert_kv("parallel-batch-ok", static_cast<std::int64_t>(pbok));
    insert_kv("parallel-avg-join-us", pb > 0 ? static_cast<std::int64_t>(pjw / pb) : 0);
    // Composite health score 0..100 for AI backoff decisions.
    std::int64_t health = kHundred;
    if (spawned > 0) {
        const auto rej = os.spawn_quota_rejects.load(std::memory_order_relaxed) +
                         os.resource_quota_rejects_total.load(std::memory_order_relaxed);
        const auto fail = os.join_fail_total.load(std::memory_order_relaxed);
        const auto bp = os.send_backpressure_total.load(std::memory_order_relaxed);
        const auto sp = std::max<std::uint64_t>(spawned, 1);
        const auto join_n = std::max<std::uint64_t>(jn, 1);
        const auto send_n = std::max<std::uint64_t>(sends + bp, 1);
        health = kHundred;
        health -= static_cast<std::int64_t>(std::min<std::uint64_t>(kForty, (rej * kForty) / sp));
        health -=
            static_cast<std::int64_t>(std::min<std::uint64_t>(kThirty, (fail * kThirty) / join_n));
        health -=
            static_cast<std::int64_t>(std::min<std::uint64_t>(kThirty, (bp * kThirty) / send_n));
        if (health < 0)
            health = 0;
    }
    insert_kv("health-score", health);
    (insert_kv("schema-1881", kLiteralOC), insert_kv("schema-health-score-compat", kLiteralOC));
    insert_kv("agent-stats-wired", 1);    // alias for query:orch-agent-stats intent
    insert_kv("mailbox-stats-wired", 1);  // alias for query:orch-mailbox-stats intent
    insert_kv("parallel-stats-wired", 1); // alias for query:orch-parallel-stats intent
    // Issue #2008: keepalive / liveness surfaces
    insert_kv("keepalive-emitted-total", static_cast<std::int64_t>(os.keepalive_emitted_total.load(
                                             std::memory_order_relaxed)));
    insert_kv("stalled-agents-total",
              static_cast<std::int64_t>(os.stalled_agents_total.load(std::memory_order_relaxed)));
    insert_kv("last-keepalive-us",
              static_cast<std::int64_t>(os.last_keepalive_us.load(std::memory_order_relaxed)));
    insert_kv("keepalive-cancels-total", static_cast<std::int64_t>(os.keepalive_cancels_total.load(
                                             std::memory_order_relaxed)));
}
// Issue #5033: query:orch-module-stats insert phase 3.
template <typename Os, typename Kv>
void RegSplitParts::orch_module_stats_part3(
    Evaluator& ev, Os& os, Kv& insert_kv, std::uint64_t spawned, std::uint64_t joined,
    std::uint64_t sends, std::uint64_t recvs, std::uint64_t failures, std::uint64_t batches,
    std::uint64_t stable_ref_refresh, std::uint64_t steal_prov, std::uint64_t linear_prev,
    std::uint64_t cm_stable, std::uint64_t cm_steal, std::uint64_t cm_lin) {
    insert_kv(
        "keepalive-helpers-spawned",
        static_cast<std::int64_t>(os.keepalive_helpers_spawned.load(std::memory_order_relaxed)));
    (insert_kv("schema-2008", kLiteralCC), insert_kv("schema-schema-compat-e", kLiteralCC));
    insert_kv("keepalive-wired", 1);
    // Issue #2159: fiber-native keepalive helper (no detached host thread).
    insert_kv("keepalive-helpers-joined-total",
              static_cast<std::int64_t>(
                  os.keepalive_helpers_joined_total.load(std::memory_order_relaxed)));
    (insert_kv("schema-2159", aura::orch::kFiberNativeKeepaliveIssue),
     insert_kv("schema-aura-orch-k-fiber-native-keepalive",
               aura::orch::kFiberNativeKeepaliveIssue));
    (insert_kv("issue-2159", aura::orch::kFiberNativeKeepaliveIssue),
     insert_kv("signature-aura-orch-k-fiber-native-keepalive",
               aura::orch::kFiberNativeKeepaliveIssue));
    insert_kv("fiber-native-keepalive-wired", 1);
    // Issue #2783: keepalive helper vs body hard-reclaim.
    insert_kv("keepalive-helper-reclaim-exit-total",
              static_cast<std::int64_t>(
                  os.keepalive_helper_reclaim_exit_total.load(std::memory_order_relaxed)));
    insert_kv("keepalive-helper-orphan-total",
              static_cast<std::int64_t>(
                  os.keepalive_helper_orphan_total.load(std::memory_order_relaxed)));
    (insert_kv("schema-2783", aura::orch::kKeepaliveHelperReclaimIssue),
     insert_kv("schema-aura-orch-k-keepalive-helper-reclaim",
               aura::orch::kKeepaliveHelperReclaimIssue));
    (insert_kv("issue-2783", aura::orch::kKeepaliveHelperReclaimIssue),
     insert_kv("signature-aura-orch-k-keepalive-helper-reclaim",
               aura::orch::kKeepaliveHelperReclaimIssue));
    insert_kv("keepalive-helper-reclaim-wired", 1);
    // Issue #2229: supervision policy metrics (RestartN path).
    // Bumped by AgentScope::watch_all(stall_timeout_ms,
    // AgentFailurePolicy) when on_stall == RestartN, plus
    // the circuit-like consecutive_stall_limit and the
    // exhausted-after-max-restarts signal. Reset-for-test
    // helper (reset_orch_module_stats_for_test) clears
    // these together with the other supervision counters.
    insert_kv("agent-restart-total",
              static_cast<std::int64_t>(os.agent_restart_total.load(std::memory_order_relaxed)));
    insert_kv("agent-restart-exhausted-total",
              static_cast<std::int64_t>(
                  os.agent_restart_exhausted_total.load(std::memory_order_relaxed)));
    insert_kv("agent-consecutive-stall-total",
              static_cast<std::int64_t>(
                  os.agent_consecutive_stall_total.load(std::memory_order_relaxed)));
    (insert_kv("schema-2229", kLiteralUB), insert_kv("schema-schema-compat-s", kLiteralUB));
    (insert_kv("issue-2229", kLiteralUB),
     insert_kv("signature-agent-consecutive-stall-total-compat", kLiteralUB));
    insert_kv("agent-failure-policy-wired", 1);
    // Issue #3052: join_all on_join_fail (Timeout/Cancelled).
    // Additive — #2229 restart keys preserved.
    insert_kv("agent-join-fail-total",
              static_cast<std::int64_t>(os.agent_join_fail_total.load(std::memory_order_relaxed)));
    (insert_kv("schema-3052", kLiteralPC),
     insert_kv("schema-agent-join-fail-total-compat", kLiteralPC));
    (insert_kv("issue-3052", kLiteralPC),
     insert_kv("signature-agent-join-fail-total-compat", kLiteralPC));
    insert_kv("join-fail-policy-wired", 1);
    // Issue #3208: production default Cancel (unset policy). Additive.
    insert_kv("agent-join-fail-action-cancel-total",
              static_cast<std::int64_t>(
                  os.agent_join_fail_action_cancel_total.load(std::memory_order_relaxed)));
    (insert_kv("schema-3208", aura::orch::kJoinFailProductionDefaultIssue),
     insert_kv("schema-aura-orch-k-join-fail-production-default",
               aura::orch::kJoinFailProductionDefaultIssue));
    (insert_kv("issue-3208", aura::orch::kJoinFailProductionDefaultIssue),
     insert_kv("signature-aura-orch-k-join-fail-production-default",
               aura::orch::kJoinFailProductionDefaultIssue));
    insert_kv("join-fail-production-default-wired", 1);
    // Issue #2887: BP-storm producer degrade under AgentScope::watch_all
    // (on_backpressure). Additive — #2228/#2535 admit reject keys
    // and #2229 restart keys preserved (AC5).
    (insert_kv("schema-2887", kLiteralVB), insert_kv("schema-schema-compat-ab", kLiteralVB));
    (insert_kv("issue-2887", kLiteralVB), insert_kv("signature-schema-compat-j", kLiteralVB));
    insert_kv("agent-bp-degrade-wired", 1);
    insert_kv("agent-bp-degrade-total",
              static_cast<std::int64_t>(os.agent_bp_degrade_total.load(std::memory_order_relaxed)));
    insert_kv("agent-bp-cancel-total",
              static_cast<std::int64_t>(os.agent_bp_cancel_total.load(std::memory_order_relaxed)));
    insert_kv("agent-bp-throttle-total", static_cast<std::int64_t>(os.agent_bp_throttle_total.load(
                                             std::memory_order_relaxed)));
    // Issue #2948: SSOT resolve_bp_threshold call counter (optional audit).
    insert_kv(
        "bp-threshold-resolve-total",
        static_cast<std::int64_t>(os.bp_threshold_resolve_total.load(std::memory_order_relaxed)));
    (insert_kv("schema-2948", aura::orch::kBpThresholdSsotIssue),
     insert_kv("schema-aura-orch-k-bp-threshold-ssot", aura::orch::kBpThresholdSsotIssue));
    (insert_kv("issue-2948", aura::orch::kBpThresholdSsotIssue),
     insert_kv("signature-aura-orch-k-bp-threshold-ssot", aura::orch::kBpThresholdSsotIssue));
    insert_kv("bp-threshold-ssot-wired", 1);
    // Issue #2925: producer self-throttle (consecutive BP budget).
    insert_kv("agent-producer-throttle-enter-total",
              static_cast<std::int64_t>(
                  os.agent_producer_throttle_enter_total.load(std::memory_order_relaxed)));
    insert_kv("agent-producer-throttle-clear-total",
              static_cast<std::int64_t>(
                  os.agent_producer_throttle_clear_total.load(std::memory_order_relaxed)));
    (insert_kv("schema-2925", kLiteralQC),
     insert_kv("schema-agent-producer-throttle-clear-total-compat", kLiteralQC));
    (insert_kv("issue-2925", kLiteralQC),
     insert_kv("signature-agent-producer-throttle-clear-total-compat", kLiteralQC));
    insert_kv("producer-bp-budget-wired", 1);
    // Issue #2972: per-mailbox inflight credit (complement BP-recent).
    insert_kv("mailbox-credit-bp-total",
              static_cast<std::int64_t>(
                  aura::serve::mf_mailbox::g_mf_mailbox_stats.mailbox_credit_bp_total.load(
                      std::memory_order_relaxed)));
    insert_kv("mailbox-inflight-hwm",
              static_cast<std::int64_t>(
                  aura::serve::mf_mailbox::g_mf_mailbox_stats.mailbox_inflight_hwm.load(
                      std::memory_order_relaxed)));
    insert_kv("mailbox-credit-wired", 1);
    (insert_kv("schema-2972", aura::serve::mf_mailbox::kMailboxCreditInflightIssue),
     insert_kv("schema-aura-serve-mf-mailbox-k-mailbox-credit-inflight",
               aura::serve::mf_mailbox::kMailboxCreditInflightIssue));
    (insert_kv("issue-2972", aura::serve::mf_mailbox::kMailboxCreditInflightIssue),
     insert_kv("signature-aura-serve-mf-mailbox-k-mailbox-credit-inflight",
               aura::serve::mf_mailbox::kMailboxCreditInflightIssue));
    // Issue #2756: workflow-level FailurePolicy composition
    // (batch + AgentScope + residual preference). Additive —
    // #2007/#2229/#2539 surfaces above preserved.
    insert_kv("workflow-compose-total",
              static_cast<std::int64_t>(os.workflow_compose_total.load(std::memory_order_relaxed)));
    insert_kv("workflow-retry-total",
              static_cast<std::int64_t>(os.workflow_retry_total.load(std::memory_order_relaxed)));
    insert_kv(
        "workflow-circuit-open-total",
        static_cast<std::int64_t>(os.workflow_circuit_open_total.load(std::memory_order_relaxed)));
    insert_kv("workflow-residual-reclaim-under-policy-total",
              static_cast<std::int64_t>(
                  os.workflow_residual_reclaim_under_policy_total.load(std::memory_order_relaxed)));
    insert_kv("workflow-failure-policy-wired",
              static_cast<std::int64_t>(
                  os.workflow_failure_policy_wired.load(std::memory_order_relaxed)));
    (insert_kv("schema-2756", kLiteralRC),
     insert_kv("schema-aura-orch-k-workflow-failure-policy", kLiteralRC));
    (insert_kv("issue-2756", kLiteralRC),
     insert_kv("signature-aura-orch-k-workflow-failure-policy", kLiteralRC));
    // Issue #2843: Aura orch:compose-workflow prim surface.
    // Additive over #2756 C++ composition; Soft never hard-denies.
    insert_kv(
        "workflow-compose-aura-total",
        static_cast<std::int64_t>(os.workflow_compose_aura_total.load(std::memory_order_relaxed)));
    insert_kv("workflow-compose-aura-wired", 1);
    (insert_kv("schema-2843", kLiteralSC),
     insert_kv("schema-aura-orch-k-workflow-compose-aura", kLiteralSC));
    (insert_kv("issue-2843", kLiteralSC),
     insert_kv("signature-aura-orch-k-workflow-compose-aura", kLiteralSC));
    // Issue #2974: multi-stage workflow run (ordered stages).
    // Additive — compose / apply / compose-aura counters above
    // stay authoritative for unused callers (AC4 / AC5).
    insert_kv("workflow-run-total",
              static_cast<std::int64_t>(os.workflow_run_total.load(std::memory_order_relaxed)));
    insert_kv(
        "workflow-stage-fail-total",
        static_cast<std::int64_t>(os.workflow_stage_fail_total.load(std::memory_order_relaxed)));
    insert_kv("workflow-run-wired", 1);
    (insert_kv("schema-2974", aura::orch::kWorkflowRunIssue),
     insert_kv("schema-aura-orch-k-workflow-run", aura::orch::kWorkflowRunIssue));
    (insert_kv("issue-2974", aura::orch::kWorkflowRunIssue),
     insert_kv("signature-aura-orch-k-workflow-run", aura::orch::kWorkflowRunIssue));
    // Issue #3206: residual cancel / join-drain action counters.
    insert_kv("workflow-residual-cancel-total",
              static_cast<std::int64_t>(
                  os.workflow_residual_cancel_total.load(std::memory_order_relaxed)));
    insert_kv("workflow-residual-join-drain-total",
              static_cast<std::int64_t>(
                  os.workflow_residual_join_drain_total.load(std::memory_order_relaxed)));
    (insert_kv("schema-3206", aura::orch::kWorkflowResidualActionIssue),
     insert_kv("schema-aura-orch-k-workflow-residual-action",
               aura::orch::kWorkflowResidualActionIssue));
    (insert_kv("issue-3206", aura::orch::kWorkflowResidualActionIssue),
     insert_kv("signature-aura-orch-k-workflow-residual-action",
               aura::orch::kWorkflowResidualActionIssue));
    // Issue #2588: Aura language surface for AgentScope supervision
    // (orch:scope-spawn / orch:scope-watch / orch:scope-join-all /
    // orch:scope-cancel-all). Per-Evaluator scope map
    // (g_evaluator_agent_scopes in src/orch/agent_scope.h) is the
    // storage container; the AgentScope objects themselves are
    // per-Evaluator and do NOT become a global agent registry
    // (#1966 / scripts/coverage/modules/orch_mvp_scope.py still guards
    // AgentRegistry / global_agent_registry).
    insert_kv("scope-spawn-total",
              static_cast<std::int64_t>(os.scope_spawn_total.load(std::memory_order_relaxed)));
    insert_kv("scope-watch-total",
              static_cast<std::int64_t>(os.scope_watch_total.load(std::memory_order_relaxed)));
    insert_kv(
        "scope-watch-restart-count",
        static_cast<std::int64_t>(os.scope_watch_restart_count.load(std::memory_order_relaxed)));
    insert_kv("scope-join-all-total",
              static_cast<std::int64_t>(os.scope_join_all_total.load(std::memory_order_relaxed)));
    insert_kv("scope-cancel-all-total",
              static_cast<std::int64_t>(os.scope_cancel_all_total.load(std::memory_order_relaxed)));
    insert_kv("scope-dropped-total",
              static_cast<std::int64_t>(os.scope_dropped_total.load(std::memory_order_relaxed)));
    (insert_kv("schema-2588", kLiteralPB), insert_kv("schema-schema-compat-x", kLiteralPB));
    (insert_kv("issue-2588", kLiteralPB),
     insert_kv("signature-scope-dropped-total-compat", kLiteralPB));
    insert_kv("orch-scope-wired", 1);
    // Issue #2631: hierarchical AgentScope — orch:scope-child prim
    // (parent.spawn_child() on existing per-Evaluator scope). The
    // child is owned by the parent; cancel_all propagates top-down
    // (#2537). Not a global registry — linter stays green.
    insert_kv("scope-child-total",
              static_cast<std::int64_t>(os.scope_child_total.load(std::memory_order_relaxed)));
    insert_kv("scope-child-wired", 1);
    (insert_kv("schema-2631", kLiteralSB),
     insert_kv("schema-scope-child-wired-compat", kLiteralSB));
    (insert_kv("issue-2631", kLiteralSB),
     insert_kv("signature-scope-child-wired-compat", kLiteralSB));
    // Issue #2751: session-level Agent directory
    // (orch:agent-directory). Per-Evaluator AgentScope snapshot —
    // not a process-global registry (MVP linter stays green).
    insert_kv("agent-directory-total",
              static_cast<std::int64_t>(os.agent_directory_total.load(std::memory_order_relaxed)));
    insert_kv("agent-directory-entries-total",
              static_cast<std::int64_t>(
                  os.agent_directory_entries_total.load(std::memory_order_relaxed)));
    insert_kv("agent-directory-wired", 1);
    (insert_kv("schema-2751", aura::orch::kAgentDirectoryIssue),
     insert_kv("schema-aura-orch-k-agent-directory", aura::orch::kAgentDirectoryIssue));
    (insert_kv("issue-2751", aura::orch::kAgentDirectoryIssue),
     insert_kv("signature-aura-orch-k-agent-directory", aura::orch::kAgentDirectoryIssue));
    // Issue #2926: session-local scope-resolve metrics.
    insert_kv("scope-resolve-total",
              static_cast<std::int64_t>(os.scope_resolve_total.load(std::memory_order_relaxed)));
    insert_kv(
        "scope-resolve-miss-total",
        static_cast<std::int64_t>(os.scope_resolve_miss_total.load(std::memory_order_relaxed)));
    (insert_kv("schema-2926", kLiteralYB), insert_kv("schema-schema-compat-ad", kLiteralYB));
    (insert_kv("issue-2926", kLiteralYB), insert_kv("signature-schema-compat-l", kLiteralYB));
    insert_kv("scope-resolve-wired", 1);
    // Issue #3125: cross-scope directory merge (orch:cross-scope-directory).
    // C++ helper: aura::orch::cross_scope_directory(span<AgentScope* const>,
    // CrossScopeFilter) — caller passes an explicit source list
    // (no global registry walk). Returns one CrossScopeSnapshot with
    // entries stamped with source_path (bp_scope_id()) + source_seq.
    // Counters mirror OrchModuleStats.cross_scope_directory_total /
    // entries_total / sources_total for dashboard fan-out observability.
    // Not a new Aura prim in this ship — Aura scripts that need
    // cross-scope merge can either call multiple orch:agent-directory
    // prims and merge at the Aura layer, or invoke the C++ helper.
    insert_kv(
        "cross-scope-directory-total",
        static_cast<std::int64_t>(os.cross_scope_directory_total.load(std::memory_order_relaxed)));
    insert_kv("cross-scope-directory-entries-total",
              static_cast<std::int64_t>(
                  os.cross_scope_directory_entries_total.load(std::memory_order_relaxed)));
    insert_kv("cross-scope-directory-sources-total",
              static_cast<std::int64_t>(
                  os.cross_scope_directory_sources_total.load(std::memory_order_relaxed)));
    (insert_kv("schema-3125", aura::orch::kCrossScopeDirectoryIssue),
     insert_kv("schema-aura-orch-k-cross-scope-directory", aura::orch::kCrossScopeDirectoryIssue));
    (insert_kv("issue-3125", aura::orch::kCrossScopeDirectoryIssue),
     insert_kv("signature-aura-orch-k-cross-scope-directory",
               aura::orch::kCrossScopeDirectoryIssue));
    insert_kv("cross-scope-directory-wired", 1);
    // Issue #2153: secondary drain residual / wait after non-Ok cancel.
    insert_kv(
        "join-drain-residual-total",
        static_cast<std::int64_t>(os.join_drain_residual_total.load(std::memory_order_relaxed)));
    // Issue #2227: hard-reclaim counter — bumps every time the
    // orch join path registers a residual fiber for force-reclaim
    // (Scheduler::note_orphan_fiber). Paired with the residual
    // counter (delta = residual-reclaim ≤ residual). Reset-for-test
    // helper (reset_orch_stats) clears both together.
    insert_kv("join-drain-residual-reclaim-total",
              static_cast<std::int64_t>(
                  os.join_drain_residual_reclaim_total.load(std::memory_order_relaxed)));
    // Issue #2743: Aura orch:agent-join status="reclaimed" outcomes.
    insert_kv(
        "agent-join-reclaimed-total",
        static_cast<std::int64_t>(os.agent_join_reclaimed_total.load(std::memory_order_relaxed)));
}
// Issue #5033: query:orch-module-stats insert phase 4 (#4026-#4139).
template <typename Os, typename Kv>
void RegSplitParts::orch_module_stats_part4(
    Evaluator& ev, Os& os, Kv& insert_kv, std::uint64_t spawned, std::uint64_t joined,
    std::uint64_t sends, std::uint64_t recvs, std::uint64_t failures, std::uint64_t batches,
    std::uint64_t stable_ref_refresh, std::uint64_t steal_prov, std::uint64_t linear_prev,
    std::uint64_t cm_stable, std::uint64_t cm_steal, std::uint64_t cm_lin) {
    (insert_kv("schema-2743", kLiteralBB), insert_kv("schema-schema-compat-z", kLiteralBB));
    (insert_kv("issue-2743", kLiteralBB), insert_kv("signature-schema-compat-i", kLiteralBB));
    // Issue #2924: wait_reclaimed_body counters (additive).
    insert_kv("wait-reclaimed-total",
              static_cast<std::int64_t>(os.wait_reclaimed_total.load(std::memory_order_relaxed)));
    insert_kv(
        "wait-reclaimed-timeout-total",
        static_cast<std::int64_t>(os.wait_reclaimed_timeout_total.load(std::memory_order_relaxed)));
    insert_kv(
        "wait-reclaimed-cleanup-total",
        static_cast<std::int64_t>(os.wait_reclaimed_cleanup_total.load(std::memory_order_relaxed)));
    (insert_kv("schema-2924", kLiteralOB), insert_kv("schema-schema-compat-ac", kLiteralOB));
    (insert_kv("issue-2924", kLiteralOB), insert_kv("signature-schema-compat-k", kLiteralOB));
    insert_kv("wait-reclaimed-wired", 1);
    // Issue #3012: production must-wait-reclaimed fail-closed +
    // dtor cleanup. Reuses wait_reclaimed_* counters (no new
    // process-global registry / no intermediate metric keys).
    (insert_kv("schema-3012", kLiteralLB),
     insert_kv("schema-must-wait-reclaimed-compat", kLiteralLB));
    (insert_kv("issue-3012", kLiteralLB),
     insert_kv("signature-must-wait-reclaimed-compat", kLiteralLB));
    insert_kv("must-wait-reclaimed-wired", 1);
    insert_kv("production-wait-reclaimed-ms-default",
              static_cast<std::int64_t>(aura::orch::kProductionWaitReclaimedMsDefault));
    // Issue #3051: Aura auto short-wait reuses wait_reclaimed_*
    // (no new process-global metric key).
    (insert_kv("schema-3051", kLiteralMB),
     insert_kv("schema-must-wait-reclaimed-wired-compat", kLiteralMB));
    (insert_kv("issue-3051", kLiteralMB),
     insert_kv("signature-must-wait-reclaimed-wired-compat", kLiteralMB));
    insert_kv("join-auto-wait-reclaimed-wired", 1);
    // Issue #2397: reclaimed vs body-still-running (additive; #2227 keys preserved).
    // Prefer Fiber process-truth gauges when available so serve-only and
    // orch-linked binaries agree; orch mirrors track the same transitions.
    insert_kv("join-drain-residual-still-running-total",
              static_cast<std::int64_t>(aura::serve::Fiber::join_drain_residual_still_running()));
    insert_kv(
        "join-drain-residual-body-retired-total",
        static_cast<std::int64_t>(aura::serve::Fiber::join_drain_residual_body_retired_total()));
    (insert_kv("schema-2397", aura::orch::kJoinDrainReclaimStillRunningIssue),
     insert_kv("schema-aura-orch-k-join-drain-reclaim-still-running",
               aura::orch::kJoinDrainReclaimStillRunningIssue));
    (insert_kv("issue-2397", aura::orch::kJoinDrainReclaimStillRunningIssue),
     insert_kv("signature-aura-orch-k-join-drain-reclaim-still-running",
               aura::orch::kJoinDrainReclaimStillRunningIssue));
    insert_kv("join-drain-reclaim-still-running-wired", 1);
    // Issue #2533: residual force-safepoint / CPU budget (additive).
    insert_kv("residual-force-safepoint-total",
              static_cast<std::int64_t>(aura::serve::Fiber::residual_force_safepoint_total()));
    insert_kv("residual-cpu-budget-exceeded-total",
              static_cast<std::int64_t>(aura::serve::Fiber::residual_cpu_budget_exceeded_total()));
    (insert_kv("schema-2533", kLiteralTC),
     insert_kv("schema-residual-cpu-budget-exceeded-total-compat", kLiteralTC));
    (insert_kv("issue-2533", kLiteralTC),
     insert_kv("signature-residual-cpu-budget-exceeded-total-compat", kLiteralTC));
    insert_kv("residual-force-safepoint-wired", 1);
    // Issue #2636: residual reclaim observability — body-age tracking
    // (steady_clock ns at mark_reclaimed → body exit / Fiber dtor).
    // gauge on max/sum (CAS on max under contention); counter on samples.
    // Source of truth is Fiber statics; OrchModuleStats mirrors via
    // aura_orch_note_residual_body_age_ms weak hook. force_safepoint_on_orphan_total
    // tracks the env-opt-in path explicitly (separate from #2533
    // unconditional residual_force_safepoint_total_ semantic).
    insert_kv("join-drain-residual-body-age-ms-max",
              static_cast<std::int64_t>(aura::serve::Fiber::join_drain_residual_body_age_ms_max()));
    insert_kv("join-drain-residual-body-age-ms-sum",
              static_cast<std::int64_t>(aura::serve::Fiber::join_drain_residual_body_age_ms_sum()));
    insert_kv(
        "join-drain-residual-body-age-samples",
        static_cast<std::int64_t>(aura::serve::Fiber::join_drain_residual_body_age_samples()));
    insert_kv("force-safepoint-on-orphan-total",
              static_cast<std::int64_t>(aura::serve::Fiber::force_safepoint_on_orphan_total()));
    insert_kv(
        "force-safepoint-on-orphan-enabled",
        static_cast<std::int64_t>(aura::serve::Fiber::force_safepoint_on_orphan_enabled() ? 1 : 0));
    (insert_kv("schema-2636", kLiteralUC),
     insert_kv("schema-force-safepoint-on-orphan-enabled-compat", kLiteralUC));
    (insert_kv("issue-2636", kLiteralUC),
     insert_kv("signature-force-safepoint-on-orphan-enabled-compat", kLiteralUC));
    insert_kv("residual-body-age-wired", 1);
    insert_kv("force-safepoint-on-orphan-wired", 1);
    // Issue #2540: cooperative yield contract (max_no_yield_ms).
    insert_kv(
        "agent-forced-yield-total",
        static_cast<std::int64_t>(os.agent_forced_yield_total.load(std::memory_order_relaxed)));
    (insert_kv("schema-2540", aura::orch::kAgentMaxNoYieldIssue),
     insert_kv("schema-aura-orch-k-agent-max-no-yield", aura::orch::kAgentMaxNoYieldIssue));
    (insert_kv("issue-2540", aura::orch::kAgentMaxNoYieldIssue),
     insert_kv("signature-aura-orch-k-agent-max-no-yield", aura::orch::kAgentMaxNoYieldIssue));
    insert_kv("agent-max-no-yield-wired", 1);
    // Issue #2585: production default coop window — bumped once per
    // spawn that injects the 50ms default under !dev_off (opt-out via
    // AURA_AGENT_MAX_NO_YIELD_MS=0 keeps zero-cost).
    insert_kv("agent-no-yield-default-applied-total",
              static_cast<std::int64_t>(
                  os.agent_no_yield_default_applied_total.load(std::memory_order_relaxed)));
    (insert_kv("schema-2585", kLiteralVC),
     insert_kv("schema-agent-no-yield-default-applied-total-compat", kLiteralVC));
    (insert_kv("issue-2585", kLiteralVC),
     insert_kv("signature-agent-no-yield-default-applied-total-compat", kLiteralVC));
    insert_kv("agent-no-yield-default-applied-wired", 1);
    // Issue #2838: production default force-lock-on-violation for
    // parallel-intend pure path. Counter bumps when the production
    // default is injected (host flag false, env unset). #2662 host
    // flag atomic still exposed via process-wide read.
    insert_kv("parallel-intend-force-lock-default-applied-total",
              static_cast<std::int64_t>(os.parallel_intend_force_lock_default_applied_total.load(
                  std::memory_order_relaxed)));
    insert_kv("parallel-intend-force-lock-host-flag",
              os.parallel_intend_force_lock_on_violation.load(std::memory_order_relaxed) ? 1 : 0);
    insert_kv("parallel-intend-force-lock-prod-default-wired", 1);
    (insert_kv("schema-2838", kLiteralWC),
     insert_kv("schema-parallel-intend-force-lock-prod-default-wired-compat-a", kLiteralWC));
    (insert_kv("issue-2838", kLiteralWC),
     insert_kv("signature-parallel-intend-force-lock-prod-default-wired-compat-a", kLiteralWC));
    // Preserve #2662 lineage sentinel on the same surface.
    (insert_kv("schema-2662", kLiteralXC),
     insert_kv("schema-parallel-intend-force-lock-prod-default-wired-compat", kLiteralXC));
    (insert_kv("issue-2662", kLiteralXC),
     insert_kv("signature-parallel-intend-force-lock-prod-default-wired-compat", kLiteralXC));
    // Issue #2543: orch self-throttle over aot-hot-update-health.
    insert_kv("orch-hot-update-health-throttle-total",
              static_cast<std::int64_t>(
                  os.orch_hot_update_health_throttle_total.load(std::memory_order_relaxed)));
    insert_kv("orch-hot-update-health-last-force-reason",
              os.orch_hot_update_health_last_force_reason.load(std::memory_order_relaxed));
    insert_kv("orch-hot-update-health-checks-total",
              static_cast<std::int64_t>(aura::compiler::g_orch_hot_update_health_checks_total.load(
                  std::memory_order_relaxed)));
    (insert_kv("schema-2543", aura::compiler::kAotHotUpdateHealthThrottleIssue),
     insert_kv("schema-aura-compiler-k-aot-hot-update-health-throttle",
               aura::compiler::kAotHotUpdateHealthThrottleIssue));
    (insert_kv("issue-2543", aura::compiler::kAotHotUpdateHealthThrottleIssue),
     insert_kv("signature-aura-compiler-k-aot-hot-update-health-throttle",
               aura::compiler::kAotHotUpdateHealthThrottleIssue));
    insert_kv("orch-hot-update-health-throttle-wired", 1);
    insert_kv("join-drain-us-total",
              static_cast<std::int64_t>(os.join_drain_us_total.load(std::memory_order_relaxed)));
    insert_kv("join-drain-default-ms", static_cast<std::int64_t>(aura::orch::kDefaultJoinDrainMs));
    (insert_kv("schema-2153", aura::orch::kJoinDrainTimeoutIssue),
     insert_kv("schema-aura-orch-k-join-drain-timeout", aura::orch::kJoinDrainTimeoutIssue));
    (insert_kv("issue-2153", aura::orch::kJoinDrainTimeoutIssue),
     insert_kv("signature-aura-orch-k-join-drain-timeout", aura::orch::kJoinDrainTimeoutIssue));
    insert_kv("join-drain-wired", 1);
    // Issue #2158: per-Evaluator agent apply mutex (no process-static orch_eval_mu).
    insert_kv("agent-apply-lock-acquisitions-total",
              static_cast<std::int64_t>(
                  os.agent_apply_lock_acquisitions_total.load(std::memory_order_relaxed)));
    insert_kv("agent-apply-lock-wait-us-total",
              static_cast<std::int64_t>(
                  os.agent_apply_lock_wait_us_total.load(std::memory_order_relaxed)));
    (insert_kv("schema-2158", aura::orch::kAgentApplyPerEvalMutexIssue),
     insert_kv("schema-aura-orch-k-agent-apply-per-eval-mutex",
               aura::orch::kAgentApplyPerEvalMutexIssue));
    (insert_kv("issue-2158", aura::orch::kAgentApplyPerEvalMutexIssue),
     insert_kv("signature-aura-orch-k-agent-apply-per-eval-mutex",
               aura::orch::kAgentApplyPerEvalMutexIssue));
    insert_kv("agent-apply-per-eval-mutex-wired", 1);
    // Issue #3216: identity-plane / handoff-token-present schema
    // sentinel. Additive keys only; no new query:* name (SlimSurface).
    (insert_kv("schema-3216", aura::orch::kIdentityPlaneHandoffBoundaryIssue),
     insert_kv("schema-aura-orch-k-identity-plane-handoff-boundary",
               aura::orch::kIdentityPlaneHandoffBoundaryIssue));
    (insert_kv("issue-3216", aura::orch::kIdentityPlaneHandoffBoundaryIssue),
     insert_kv("signature-aura-orch-k-identity-plane-handoff-boundary",
               aura::orch::kIdentityPlaneHandoffBoundaryIssue));
    insert_kv("identity-plane-wired", 1);
    // Issue #3220: host-forget risk after production auto-wait Timeout
    // (reuse query:orch-module-stats; no new query:*).
    insert_kv("host-forget-reclaimed-risk-total",
              static_cast<std::int64_t>(
                  os.host_forget_reclaimed_risk_total.load(std::memory_order_relaxed)));
    (insert_kv("schema-3220", aura::orch::kReclaimedPendingLifecycleIssue),
     insert_kv("schema-aura-orch-k-reclaimed-pending-lifecycle",
               aura::orch::kReclaimedPendingLifecycleIssue));
    (insert_kv("issue-3220", aura::orch::kReclaimedPendingLifecycleIssue),
     insert_kv("signature-aura-orch-k-reclaimed-pending-lifecycle",
               aura::orch::kReclaimedPendingLifecycleIssue));
    insert_kv("reclaimed-pending-lifecycle-wired", 1);
    // Issue #3250: RestartN no-spec skip (additive; append, no
    // insert in the middle of prior restart keys).
    insert_kv("agent-restart-skipped-no-spec-total",
              static_cast<std::int64_t>(
                  os.agent_restart_skipped_no_spec_total.load(std::memory_order_relaxed)));
    (insert_kv("schema-3250", aura::orch::kRestartNSpecBoundaryIssue),
     insert_kv("schema-aura-orch-k-restart-n-spec-boundary",
               aura::orch::kRestartNSpecBoundaryIssue));
    (insert_kv("issue-3250", aura::orch::kRestartNSpecBoundaryIssue),
     insert_kv("signature-aura-orch-k-restart-n-spec-boundary",
               aura::orch::kRestartNSpecBoundaryIssue));
    insert_kv("restart-n-spec-boundary-wired", 1);
    // Issue #3251: unified deny-class (additive; append).
    (insert_kv("schema-3251", aura::orch::kAgentDenyClassIssue),
     insert_kv("schema-aura-orch-k-agent-deny-class", aura::orch::kAgentDenyClassIssue));
    (insert_kv("issue-3251", aura::orch::kAgentDenyClassIssue),
     insert_kv("signature-aura-orch-k-agent-deny-class", aura::orch::kAgentDenyClassIssue));
    insert_kv("agent-deny-class-wired", 1);
    // Issue #3334: typed abandon after production Reclaimed Timeout
    // (reuse query:orch-module-stats; no new query:*).
    insert_kv("reclaimed-abandon-total", static_cast<std::int64_t>(os.reclaimed_abandon_total.load(
                                             std::memory_order_relaxed)));
    (insert_kv("schema-3334", aura::orch::kReclaimedAbandonIssue),
     insert_kv("schema-aura-orch-k-reclaimed-abandon", aura::orch::kReclaimedAbandonIssue));
    (insert_kv("issue-3334", aura::orch::kReclaimedAbandonIssue),
     insert_kv("signature-aura-orch-k-reclaimed-abandon", aura::orch::kReclaimedAbandonIssue));
    insert_kv("reclaimed-abandon-wired", 1);
    // Issue #3529: production reclaim-stuck quota recycle.
    // Additive on existing query:orch-module-stats (no new query:*).
    insert_kv("reclaimed-quota-force-released-total",
              static_cast<std::int64_t>(
                  os.reclaimed_quota_force_released_total.load(std::memory_order_relaxed)));
    (insert_kv("schema-3529", aura::orch::kReclaimedQuotaForceReleaseIssue),
     insert_kv("schema-aura-orch-k-reclaimed-quota-force-release",
               aura::orch::kReclaimedQuotaForceReleaseIssue));
    (insert_kv("issue-3529", aura::orch::kReclaimedQuotaForceReleaseIssue),
     insert_kv("signature-aura-orch-k-reclaimed-quota-force-release",
               aura::orch::kReclaimedQuotaForceReleaseIssue));
    insert_kv("reclaimed-quota-force-released-wired", 1);
    // Issue #3564: name-table / Scope find+put recycle (same counter).
    (insert_kv("schema-3564", aura::orch::kReclaimedNameTableQuotaRecycleIssue),
     insert_kv("schema-aura-orch-k-reclaimed-name-table-quota-recycle",
               aura::orch::kReclaimedNameTableQuotaRecycleIssue));
    (insert_kv("issue-3564", aura::orch::kReclaimedNameTableQuotaRecycleIssue),
     insert_kv("signature-aura-orch-k-reclaimed-name-table-quota-recycle",
               aura::orch::kReclaimedNameTableQuotaRecycleIssue));
    // Issue #3733: live OrchModuleStats atomics that C++ tests
    // already read but the Agent facade omitted. APPEND only;
    // do not insert in the middle of prior keys / the struct.
    insert_kv(
        "spawn-tenant-required-total",
        static_cast<std::int64_t>(os.spawn_tenant_required_total.load(std::memory_order_relaxed)));
    insert_kv("spawn-bp-admit-reject-override-total",
              static_cast<std::int64_t>(
                  os.spawn_bp_admit_reject_override_total.load(std::memory_order_relaxed)));
    insert_kv("join-reclaimed-deferred-cleanup-total",
              static_cast<std::int64_t>(
                  os.join_reclaimed_deferred_cleanup_total.load(std::memory_order_relaxed)));
    insert_kv(
        "handoff-join-via-token-total",
        static_cast<std::int64_t>(os.handoff_join_via_token_total.load(std::memory_order_relaxed)));
    insert_kv("handoff-join-via-token-timeout-total",
              static_cast<std::int64_t>(
                  os.handoff_join_via_token_timeout_total.load(std::memory_order_relaxed)));
    insert_kv("reclaimed-dtor-under-account-total",
              static_cast<std::int64_t>(
                  os.reclaimed_dtor_under_account_total.load(std::memory_order_relaxed)));
    insert_kv("workflow-apply-total",
              static_cast<std::int64_t>(os.workflow_apply_total.load(std::memory_order_relaxed)));
    (insert_kv("schema-3733", kLiteralYC),
     insert_kv("schema-workflow-apply-total-compat", kLiteralYC));
    (insert_kv("issue-3733", kLiteralYC),
     insert_kv("signature-workflow-apply-total-compat", kLiteralYC));
    insert_kv("orch-module-stats-overflow-wired", 1);
    // Issue #4022: RestartN spawn-admit deny (additive; append on
    // existing query:orch-module-stats — no new query:* key).
    insert_kv("agent-restart-spawn-denied-total",
              static_cast<std::int64_t>(
                  os.agent_restart_spawn_denied_total.load(std::memory_order_relaxed)));
    (insert_kv("schema-4022", aura::orch::kRestartNSpawnAdmitDenyIssue),
     insert_kv("schema-aura-orch-k-restart-n-spawn-admit-deny",
               aura::orch::kRestartNSpawnAdmitDenyIssue));
    (insert_kv("issue-4022", aura::orch::kRestartNSpawnAdmitDenyIssue),
     insert_kv("signature-aura-orch-k-restart-n-spawn-admit-deny",
               aura::orch::kRestartNSpawnAdmitDenyIssue));
    insert_kv("restart-n-spawn-admit-deny-wired", 1);
    // Issue #4026: import_proxy recv deny (additive; append on
    // existing query:orch-module-stats — no new query:* key).
    insert_kv("recv-proxy-denied-total", static_cast<std::int64_t>(os.recv_proxy_denied_total.load(
                                             std::memory_order_relaxed)));
    (insert_kv("schema-4026", aura::orch::kRecvProxyDeniedIssue),
     insert_kv("schema-aura-orch-k-recv-proxy-denied", aura::orch::kRecvProxyDeniedIssue));
    (insert_kv("issue-4026", aura::orch::kRecvProxyDeniedIssue),
     insert_kv("signature-aura-orch-k-recv-proxy-denied", aura::orch::kRecvProxyDeniedIssue));
    insert_kv("recv-proxy-denied-wired", 1);
    // Issue #4139: observe-join source-pending counter (additive;
    // append on existing query:orch-module-stats — no key rename,
    // no new query:*).
    insert_kv("handoff-join-via-token-source-pending-total",
              static_cast<std::int64_t>(
                  os.handoff_join_via_token_source_pending_total.load(std::memory_order_relaxed)));
    (insert_kv("schema-4139", aura::orch::kJoinTokenSourcePendingIssue),
     insert_kv("schema-aura-orch-k-join-token-source-pending",
               aura::orch::kJoinTokenSourcePendingIssue));
    (insert_kv("issue-4139", aura::orch::kJoinTokenSourcePendingIssue),
     insert_kv("signature-aura-orch-k-join-token-source-pending",
               aura::orch::kJoinTokenSourcePendingIssue));
    insert_kv("handoff-join-source-pending-wired", 1);
}
// Issue #5033: (orch:agent-export-via-token / agent-import-via-token).
template <typename AddFn>
void RegSplitParts::register_agent_token_primitives(Evaluator& ev, AddFn& add) {
    // Issue #3089: cross-Evaluator handoff — Aura surface.
    // (orch:agent-export-via-token name) → handoff-token hash
    // Looks up the handle by name on the current Evaluator, exports a
    // portable HandoffToken (mailbox + liveness + coop + observed fiber),
    // stages it in the process-local handoff token stash, and returns a
    // hash. The token is consumed on subsequent import. No global
    // AgentRegistry (stash is named `g_handoff_token_stash`, not
    // AgentRegistry; orch_mvp_scope.py forbids AgentRegistry but
    // accepts the handoff-token stash as a transient token stage).
    add("orch:agent-export-via-token", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty() || !types::is_string(a[0]))
            return types::make_string(0);
        const auto name_idx = types::as_string_idx(a[0]);
        if (name_idx >= ev.string_heap_.size())
            return types::make_string(0);
        const auto& name = ev.string_at(name_idx);
        // Issue #3727 / #3729: export a scope-spawned name via
        // resolve_aura_agent. Token stages on Evaluator::handoff_tokens_
        // (bounded). Process g_handoff_token_stash is hash→Evaluator*
        // routing only — not AgentRegistry.
        auto* hp = resolve_aura_agent(ev, name);
        if (!hp)
            return types::make_string(0);
        auto tok = aura::orch::agent_export_handoff(*hp);
        const auto hash = handoff_stash_put(ev, std::move(tok));
        if (hash.empty())
            return types::make_string(0);
        const auto idx = ev.push_string_heap(hash);
        return types::make_string(idx);
    });
    // (orch:agent-import-via-token hash) → local name
    // Looks up the staged token, creates a proxy handle on the current
    // Evaluator, registers it under a generated name. The proxy shares
    // the source's mailbox / liveness / coop (via shared_ptr) and
    // observes the source's fiber state (raw pointer, source-owned).
    // Reservation stays with the source (proxy has reserved_memory_bytes
    // == 0 so release_reservation_if_any is a no-op on dtor). The
    // source's Scope remains the owner of the body fiber. Issue #3930:
    // join_agent / orch:agent-join on the proxy is Invalid (import_proxy)
    // — it must not cancel/drain/detach the shared fiber/mailbox.
    add("orch:agent-import-via-token", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty() || !types::is_string(a[0]))
            return types::make_string(0);
        const auto hash_idx = types::as_string_idx(a[0]);
        if (hash_idx >= ev.string_heap_.size())
            return types::make_string(0);
        const auto& hash = ev.string_at(hash_idx);
        aura::orch::HandoffToken tok;
        bool took = ev.handoff_tokens_ && ev.handoff_tokens_->take(hash, tok);
        if (!took) {
            auto* src = handoff_stash_src(hash);
            if (src && src != &ev && src->handoff_tokens_)
                took = src->handoff_tokens_->take(hash, tok);
        }
        if (!took)
            return types::make_string(0);
        aura::compiler::g_handoff_token_stash.unroute(hash);
        (void)orch_scheduler();
        auto h = aura::orch::agent_import_handoff(std::move(tok), static_cast<void*>(&ev),
                                                  orch_scheduler());
        const auto new_name = std::string("proxy-") + std::to_string(h.id);
        h.name = new_name;
        if (!ev.agent_names_)
            return types::make_string(0);
        if (ev.agent_names_->put(std::move(h)) == nullptr)
            return types::make_string(0);
        const auto idx = ev.push_string_heap(new_name);
        return types::make_string(idx);
    });
}
// Issue #5033: (orch:join-via-token ...).
template <typename AddFn>
void RegSplitParts::register_join_via_token_primitive(Evaluator& ev, AddFn& add) {
    auto build_orch_hash =
        [&ev](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
        return RegSplitParts::build_orch_hash(ev, kv);
    };
    auto orch_keyword_key = [&ev](const EvalValue& v) -> std::string {
        return RegSplitParts::orch_keyword_key(ev, v);
    };
    auto add_handoff_token_present = [](std::vector<std::pair<std::string, EvalValue>>& kv,
                                        bool present) {
        if (!aura::compiler::typed_audit::production_defaults_active())
            return;
        kv.emplace_back("handoff-token-present", make_bool(present));
        (kv.emplace_back("schema-3216", make_int(aura::orch::kIdentityPlaneHandoffBoundaryIssue)),
         kv.emplace_back("schema-aura-orch-k-identity-plane-handoff-boundary",
                         make_int(aura::orch::kIdentityPlaneHandoffBoundaryIssue)));
        (kv.emplace_back("issue-3216", make_int(aura::orch::kIdentityPlaneHandoffBoundaryIssue)),
         kv.emplace_back("signature-aura-orch-k-identity-plane-handoff-boundary",
                         make_int(aura::orch::kIdentityPlaneHandoffBoundaryIssue)));
    };
    // Issue #3273: observation-only contract on the Aura hash. Stamped on
    // every orch:join-via-token result (valid + invalid paths) so Agents
    // can distinguish "I joined my handle" (join_agent ownership) from
    // "I observed a remote body" (token observation). ownership=source is
    // always true — the importer never releases the source reservation /
    // detaches the source mailbox; there is no ownership-transfer mode.
    // Production-only intern (Soft / Off: one production_defaults load,
    // no string).
    auto add_handoff_observation_only = [&ev](std::vector<std::pair<std::string, EvalValue>>& kv) {
        if (!aura::compiler::typed_audit::production_defaults_active())
            return;
        auto oidx = ev.push_string_heap("source");
        kv.emplace_back("observation-only", make_bool(true));
        kv.emplace_back("ownership", make_string(oidx));
        kv.emplace_back("reservation-held-by-source", make_bool(true));
        (kv.emplace_back("schema-3273", make_int(aura::orch::kHandoffObservationOnlyIssue)),
         kv.emplace_back("schema-aura-orch-k-handoff-observation-only",
                         make_int(aura::orch::kHandoffObservationOnlyIssue)));
        (kv.emplace_back("issue-3273", make_int(aura::orch::kHandoffObservationOnlyIssue)),
         kv.emplace_back("signature-aura-orch-k-handoff-observation-only",
                         make_int(aura::orch::kHandoffObservationOnlyIssue)));
        kv.emplace_back("handoff-observation-only-wired", make_int(1));
    };
    // Issue #3148: cross-Evaluator lifecycle close — Aura surface.
    // (orch:join-via-token token-hash [:timeout-ms n]) → hash
    // Reads the staged token (created by orch:agent-export-via-token),
    // observes the source-owned fiber via join_via_handoff (read-only;
    // does NOT modify source handle / release source reservation /
    // detach source mailbox), and returns a hash with status / wait-us
    // / still-running / source-reclaimed-deferred /
    // source-must-wait-reclaimed. The token stays in the stash after
    // the call so the importer may re-observe. No process-global
    // AgentRegistry (#3089 / #1966 lineage preserved). Reuses the
    // handoff_join_via_token_total counter pair bumped by the C++
    // helper (no new query key, no metrics middle insertion per AC6).
    // Issue #3273: every result (valid + invalid) carries
    // observation-only=#t / ownership="source" /
    // reservation-held-by-source=#t under production so Agents cannot
    // confuse this with join_agent ownership. Cross-Eval stays an
    // explicit token pass; no plane merge (#3216), no registry.
    // Issue #4139: observe-only join is NOT reclaim-complete — an
    // ok/true status with source-must-wait-reclaimed=#t leaves the
    // source Evaluator owing ensure_reclaimed_cleanup / Scope sweep /
    // join (mailbox + quota still held by the source). Production
    // observability: query:orch-module-stats exposes
    // handoff-join-via-token-source-pending-total (bumped by the C++
    // helper when the observe result carries a pending source snapshot;
    // no key rename, no mid-struct insert).
    add("orch:join-via-token",
        [&ev, build_orch_hash, orch_keyword_key, add_handoff_token_present,
         add_handoff_observation_only](std::span<const EvalValue> a) -> EvalValue {
            auto make_invalid_hash = [&]() {
                std::vector<std::pair<std::string, EvalValue>> kv = {
                    {"ok", make_bool(false)},
                    {"status",
                     [&] {
                         auto s = ev.push_string_heap("invalid");
                         return make_string(s);
                     }()},
                    {"wait-us", make_int(0)},
                    {"still-running", make_bool(false)},
                    {"source-reclaimed-deferred", make_bool(false)},
                    {"source-must-wait-reclaimed", make_bool(false)},
                    {"schema", make_int(kLiteralFB)},
                    {"issue-3148", make_int(kLiteralZC)},
                    {"signature-schema-compat-m", make_int(kLiteralZC)},
                };
                // Issue #3216: token not staged (production-only intern).
                add_handoff_token_present(kv, false);
                // Issue #3273: observation-only contract on every result.
                add_handoff_observation_only(kv);
                return build_orch_hash(kv);
            };
            if (a.empty() || !types::is_string(a[0]))
                return make_invalid_hash();
            const auto hash_idx = types::as_string_idx(a[0]);
            if (hash_idx >= ev.string_heap_.size())
                return make_invalid_hash();
            const auto& hash = ev.string_at(hash_idx);
            aura::orch::HandoffToken tok_snapshot;
            auto* src = handoff_stash_src(hash);
            if (!src || !src->handoff_tokens_ || !src->handoff_tokens_->peek(hash, tok_snapshot)) {
                aura::compiler::g_handoff_token_stash.unroute(hash);
                return make_invalid_hash();
            }
            // Snapshot (token stays in stash — importer may re-observe
            // until join TTL / cap eviction, #3729).
            aura::orch::JoinViaTokenPolicy jp;
            for (std::size_t i = 1; i + 1 < a.size(); i += 2) {
                auto k = orch_keyword_key(a[i]);
                if ((k == "timeout-ms" || k == "timeout_ms") && types::is_int(a[i + 1])) {
                    jp.timeout_ms = static_cast<std::uint64_t>(
                        std::max<std::int64_t>(0, types::as_int(a[i + 1])));
                }
            }
            auto res = aura::orch::join_via_handoff(tok_snapshot, jp);
            const char* st = "ok";
            switch (res.status) {
                case aura::serve::JoinStatus::Ok:
                    st = "ok";
                    break;
                case aura::serve::JoinStatus::Timeout:
                    st = "timeout";
                    break;
                case aura::serve::JoinStatus::Cancelled:
                    st = "cancelled";
                    break;
                case aura::serve::JoinStatus::Invalid:
                    st = res.source_gone ? "source-gone" : "invalid";
                    break;
                case aura::serve::JoinStatus::Reclaimed:
                    st = "reclaimed";
                    break;
            }
            std::vector<std::pair<std::string, EvalValue>> kv = {
                {"ok", make_bool(res.status == aura::serve::JoinStatus::Ok ||
                                 res.status == aura::serve::JoinStatus::Reclaimed)},
                {"status",
                 [&] {
                     auto s = ev.push_string_heap(st);
                     return make_string(s);
                 }()},
                {"wait-us", make_int(static_cast<std::int64_t>(res.wait_us))},
                {"still-running", make_bool(res.still_running)},
                {"source-reclaimed-deferred", make_bool(res.source_reclaimed_deferred)},
                {"source-must-wait-reclaimed", make_bool(res.source_must_wait_reclaimed)},
                {"schema", make_int(kLiteralFB)},
                {"issue-3148", make_int(kLiteralZC)},
                {"signature-schema-compat-m", make_int(kLiteralZC)},
                {"handoff-join-via-token-wired", make_int(1)},
                {"source-gone", make_bool(res.source_gone)},
                {"schema-4004", make_int(aura::orch::kHandoffSourceLiveIssue)},
                {"schema-aura-orch-k-handoff-source-live",
                 make_int(aura::orch::kHandoffSourceLiveIssue)},
                {"issue-4004", make_int(aura::orch::kHandoffSourceLiveIssue)},
                {"signature-aura-orch-k-handoff-source-live",
                 make_int(aura::orch::kHandoffSourceLiveIssue)},
            };
            // Issue #3216: token was staged (not a fourth identity plane).
            add_handoff_token_present(kv, true);
            // Issue #3273: observation-only contract on the valid result —
            // ownership=source / observation-only=#t /
            // reservation-held-by-source=#t (production intern).
            add_handoff_observation_only(kv);
            return build_orch_hash(kv);
        });
}
// Issue #5033: strategy / orch registration helpers (shared by the peeled parts).
EvalValue
RegSplitParts::parallel_intend_build_hash(Evaluator& ev,
                                          std::span<const std::pair<std::string, EvalValue>> kv) {
    // FlatHashTable probes with (cap-1) mask → capacity must be power of 2.
    // #2007 added retries/circuit keys; kv*2 can become non-pow2 (e.g. 20).
    std::size_t need = std::max<std::size_t>(kBits16, kv.size() * 2);
    std::size_t cap = kBits16;
    while (cap < need)
        cap <<= 1;
    auto* ht = FlatHashTable::create(cap);
    if (!ht)
        return make_void();
    auto meta = ht->metadata();
    auto keys = ht->keys();
    auto vals = ht->values();
    auto hcap = ht->capacity;
    for (auto& [k, v] : kv) {
        std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
        for (char c : k)
            h = (h ^ static_cast<std::uint8_t>(c)) * ::aura::compiler::stats::kFnvPrime;
        const auto fp = ::aura::compiler::hash::fingerprint(h);
        auto kidx = ev.push_string_heap(k);
        EvalValue key_ev = make_string(kidx);
        bool inserted = false;
        for (std::size_t at = 0; at < hcap; ++at) {
            auto slot = ((h >> 1) + at) & (hcap - 1);
            if (meta[slot] == ::aura::compiler::hash::kEmptySlot) {
                meta[slot] = fp;
                keys[slot] = key_ev.val;
                vals[slot] = v.val;
                ht->size++;
                inserted = true;
                break;
            }
        }
        if (!inserted) {
            FlatHashTable::destroy(ht);
            return make_void();
        }
    }
    std::size_t hidx = 0;
    {
        // Issue #4860: unlocked size()+push_back raced a concurrent publish
        // (double free). Index read, push and stamp are one critical section.
        std::scoped_lock hlock(ev.hash_tables_mutex());
        std::scoped_lock slock(ev.alloc_storage_lock_);
        hidx = g_hash_tables.size();
        g_hash_tables.push_back(ht);
        if (g_hash_tenants.size() < g_hash_tables.size())
            g_hash_tenants.resize(g_hash_tables.size(), 0);
        g_hash_tenants[hidx] = ev.capability_tenant_id();
    }
    return make_hash(hidx);
}
EvalValue RegSplitParts::build_orch_hash(Evaluator& ev,
                                         std::span<const std::pair<std::string, EvalValue>> kv) {
    // FlatHashTable probes with (cap-1) mask → capacity must be power of 2.
    std::size_t need = std::max<std::size_t>(kBits16, kv.size() * 2);
    std::size_t cap = kBits16;
    while (cap < need)
        cap <<= 1;
    auto* ht = FlatHashTable::create(cap);
    if (!ht)
        return make_void();
    auto meta = ht->metadata();
    auto keys = ht->keys();
    auto vals = ht->values();
    auto hcap = ht->capacity;
    for (auto& [k, v] : kv) {
        std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
        for (char c : k)
            h = (h ^ static_cast<std::uint8_t>(c)) * ::aura::compiler::stats::kFnvPrime;
        const auto fp = ::aura::compiler::hash::fingerprint(h);
        auto kidx = ev.push_string_heap(k);
        EvalValue key_ev = make_string(kidx);
        bool inserted = false;
        for (std::size_t at = 0; at < hcap; ++at) {
            auto slot = ((h >> 1) + at) & (hcap - 1);
            if (meta[slot] == ::aura::compiler::hash::kEmptySlot) {
                meta[slot] = fp;
                keys[slot] = key_ev.val;
                vals[slot] = v.val;
                ht->size++;
                inserted = true;
                break;
            }
        }
        if (!inserted) {
            FlatHashTable::destroy(ht);
            return make_void();
        }
    }
    // Issue #4854: publish through the evaluator's hash free list - the
    // (hash) prim's path (#4613) - instead of appending to the process
    // registry. A raw push_back leaves the slot owned by NOBODY: the
    // sweep only releases tables THIS evaluator minted (hash_owned_),
    // so every orch result hash kept its ~560-byte table block for the
    // process lifetime. One agent/scope round mints ~23 result hashes,
    // so a long-running orch host grew its heap linearly (~0.8 KB per
    // agent / scope task) even after the fiber / mailbox / eval
    // retainers were released. mint_hash_table marks the owner, charges
    // the reclaim window by the table's real bytes (#4613) and reuses a
    // slot the sweep released.
    // Issue #4831: an agent body (orch:agent-recv / agent-reply on its
    // fiber thread) and the caller thread (orch:agent-ask) both mint
    // result hashes. Same locks the (hash) prim holds: the registry
    // mutex first (the sweep's mark phase copies the registry under
    // it), then the recursive storage lock inside the mint.
    std::scoped_lock hlock(ev.hash_tables_mutex());
    std::scoped_lock slock(ev.alloc_storage_lock_);
    const std::size_t hidx = ev.mint_hash_table(ht);
    // Issue #4110 / #4296: the published slot's owner is the EXECUTING
    // evaluator. mint_hash_table stamps the same principal; the inline
    // stamp keeps this alloc site's owner stamp visible (the #4110 /
    // #4093 source-cite checks anchor on it).
    g_hash_tenants[hidx] = ev.capability_tenant_id();
    return make_hash(hidx);
}
std::string RegSplitParts::orch_keyword_key(Evaluator& ev, const EvalValue& v) {
    std::string k;
    if (types::is_string(v))
        k = heap_str_from(ev.string_heap_, v);
    else if (types::is_keyword(v)) {
        auto ki = types::as_keyword_idx(v);
        if (ki < ev.keyword_table_.size())
            k = ev.keyword_table_[ki];
    } else if (types::is_symbol(v)) {
        // Issue #4727: a quoted identifier atom ('fail-fast / 'cancel) is
        // an interned symbol now, no longer a string/keyword. The orch
        // policy grammar keeps accepting the quoted spelling, so read
        // the name off the symbol table (same shape as
        // evaluator_primitives_char.cpp view_kind_of).
        const auto si = static_cast<std::size_t>(types::as_symbol_idx(v));
        const auto st = ev.symbol_table();
        if (si < st.size())
            k = st[si];
    }
    while (!k.empty() && k[0] == ':')
        k = k.substr(1);
    return k;
}
// Issue #3216: additive identity-plane intern, production-only.
// Soft / Off: one load of production_defaults_active, no string intern.
// Issue #3251: unified deny-class intern, production-only.
// Soft / success: one production_defaults load, no string intern.
template <typename DenyClass>
void RegSplitParts::add_deny_class(Evaluator& ev,
                                   std::vector<std::pair<std::string, EvalValue>>& kv,
                                   DenyClass cls, std::string_view detail, std::uint64_t retry_ms,
                                   bool emit_retry) {
    if (cls == aura::orch::AgentDenyClass::None)
        return;
    if (!aura::compiler::typed_audit::production_defaults_active())
        return;
    const char* name = aura::orch::agent_deny_class_name(cls);
    if (!name)
        return;
    auto cidx = ev.push_string_heap(name);
    kv.emplace_back("deny-class", make_string(cidx));
    if (!detail.empty()) {
        auto didx = ev.push_string_heap(std::string(detail));
        kv.emplace_back("deny-detail", make_string(didx));
    }
    if (emit_retry)
        kv.emplace_back("retry-after-ms", make_int(static_cast<std::int64_t>(retry_ms)));
    (kv.emplace_back("schema-3251", make_int(aura::orch::kAgentDenyClassIssue)),
     kv.emplace_back("schema-aura-orch-k-agent-deny-class",
                     make_int(aura::orch::kAgentDenyClassIssue)));
    (kv.emplace_back("issue-3251", make_int(aura::orch::kAgentDenyClassIssue)),
     kv.emplace_back("signature-aura-orch-k-agent-deny-class",
                     make_int(aura::orch::kAgentDenyClassIssue)));
}
void RegSplitParts::add_identity_plane(Evaluator& ev,
                                       std::vector<std::pair<std::string, EvalValue>>& kv,
                                       const char* plane) {
    if (!aura::compiler::typed_audit::production_defaults_active())
        return;
    auto pidx = ev.push_string_heap(plane);
    kv.emplace_back("identity-plane", make_string(pidx));
    (kv.emplace_back("schema-3216", make_int(aura::orch::kIdentityPlaneHandoffBoundaryIssue)),
     kv.emplace_back("schema-aura-orch-k-identity-plane-handoff-boundary",
                     make_int(aura::orch::kIdentityPlaneHandoffBoundaryIssue)));
    (kv.emplace_back("issue-3216", make_int(aura::orch::kIdentityPlaneHandoffBoundaryIssue)),
     kv.emplace_back("signature-aura-orch-k-identity-plane-handoff-boundary",
                     make_int(aura::orch::kIdentityPlaneHandoffBoundaryIssue)));
}
// Issue #3220: additive lifecycle=reclaimed-pending. Production-only
// intern (Soft: one production_defaults load, no string).
void RegSplitParts::add_reclaimed_pending_lifecycle(
    Evaluator& ev, std::vector<std::pair<std::string, EvalValue>>& kv, bool pending) {
    if (!pending)
        return;
    if (!aura::compiler::typed_audit::production_defaults_active())
        return;
    auto lidx = ev.push_string_heap("reclaimed-pending");
    kv.emplace_back("lifecycle", make_string(lidx));
    (kv.emplace_back("schema-3220", make_int(aura::orch::kReclaimedPendingLifecycleIssue)),
     kv.emplace_back("schema-aura-orch-k-reclaimed-pending-lifecycle",
                     make_int(aura::orch::kReclaimedPendingLifecycleIssue)));
    (kv.emplace_back("issue-3220", make_int(aura::orch::kReclaimedPendingLifecycleIssue)),
     kv.emplace_back("signature-aura-orch-k-reclaimed-pending-lifecycle",
                     make_int(aura::orch::kReclaimedPendingLifecycleIssue)));
}
// Issue #3444: optional :path / :child-index addressing. Omit →
// the per-Evaluator root (today). Invalid walk → nullptr. No extra
// atomic on the omit-path arm.
bool RegSplitParts::parse_scope_addr_kw(Evaluator& ev, std::string_view k, const EvalValue& val,
                                        std::string& path,
                                        std::optional<std::int64_t>& child_index) {
    if ((k == "path" || k == "scope-path" || k == "scope_path") && types::is_string(val)) {
        path = heap_str_from(ev.string_heap_, val);
        return true;
    }
    if ((k == "child-index" || k == "child_index") && types::is_int(val)) {
        child_index = types::as_int(val);
        return true;
    }
    return false;
}
template <typename Scope>
Scope* RegSplitParts::resolve_scope_addr(Scope& root, const std::string& path,
                                         std::optional<std::int64_t> child_index) {
    if (!path.empty())
        return root.resolve_scope_path(path);
    if (child_index.has_value()) {
        if (*child_index < 0)
            return nullptr;
        return root.resolve_scope_path(std::to_string(*child_index));
    }
    return &root;
}
EvalValue RegSplitParts::make_scope_addr_fail(Evaluator& ev, int schema, const char* status,
                                              const char* error) {
    auto build_orch_hash =
        [&ev](std::span<const std::pair<std::string, EvalValue>> kv) -> EvalValue {
        return RegSplitParts::build_orch_hash(ev, kv);
    };
    const auto sidx = ev.push_string_heap(status);
    std::vector<std::pair<std::string, EvalValue>> kv = {
        {"ok", make_bool(false)},
        {"schema", make_int(schema)},
        {"status", make_string(sidx)},
        {"schema-3444", make_int(aura::orch::kScopeChildAddressIssue)},
        {"schema-aura-orch-k-scope-child-address", make_int(aura::orch::kScopeChildAddressIssue)},
        {"issue-3444", make_int(aura::orch::kScopeChildAddressIssue)},
        {"signature-aura-orch-k-scope-child-address",
         make_int(aura::orch::kScopeChildAddressIssue)},
    };
    if (error && *error) {
        const auto eidx = ev.push_string_heap(error);
        kv.push_back({"error", make_string(eidx)});
    }
    return build_orch_hash(kv);
}
// Issue #2588 AC1 + AC4: orch:scope-join-all — cancel + drain + reservation
// release for every handle in the scope. Returns hash {ok, status,
// wait-us, joined-count, cancelled, schema=2588}.
// Issue #3050: `status` is the batch aggregate (worst-case / first
// non-Ok). Per-agent Reclaimed vs Done is authoritative on the
// AgentHandle (must_wait_reclaimed / reservation-held /
// reclaimed_deferred_cleanup) and on subsequent orch:scope-resolve.
// Issue #4851 / #4858: resolve the on-join-fail keyword once. An unknown
// name is a hard error (never a silent report-only), and "restart"
// without :max-restarts still gets one attempt of fuel.
template <typename Policy>
std::optional<std::string>
RegSplitParts::resolve_join_fail_policy(std::string_view name,
                                        std::optional<std::uint32_t> max_restarts, Policy& out) {
    if (name.empty()) {
        if (!max_restarts.has_value())
            return std::nullopt;
        return std::string("orch:scope-join-all: :max-restarts requires :on-join-fail "
                           "\"restart-n\"");
    }
    aura::orch::AgentFailurePolicy p;
    if (name == "cancel") {
        p.on_join_fail = aura::orch::AgentFailureAction::Cancel;
    } else if (name == "restart" || name == "restart-n" || name == "restart_n") {
        p.on_join_fail = aura::orch::AgentFailureAction::RestartN;
        p.max_restarts = 1;
    } else if (name == "throttle") {
        p.on_join_fail = aura::orch::AgentFailureAction::Throttle;
    } else if (name == "report-only" || name == "report_only") {
        p.on_join_fail = aura::orch::AgentFailureAction::ReportOnly;
    } else {
        return std::string("orch:scope-join-all: unknown :on-join-fail \"") + std::string(name) +
               "\" (expected cancel / restart-n / throttle / report-only)";
    }
    if (max_restarts.has_value())
        p.max_restarts = *max_restarts;
    out = p;
    return std::nullopt;
}
// Issue #5006: five orchestration verbs — spawn / send / recv / join / cancel.
// The kernel face of orchestration is one name per primitive: spawn is
// fiber:spawn, send/recv are the channel pair, join and cancel are fiber:join /
// fiber:cancel. std/orch composes exactly these five and owns everything else
// the orch: prefix used to carry (workflow, supervision, tokens, directory,
// metrics). The prefixed names they replace stay registered one release cycle
// as deprecated aliases (#5008 channel).
template <typename AddFn>
void RegSplitParts::register_orch_verb_primitives(Evaluator& ev, AddFn& add) {
    auto alias = [&ev](const char* target, std::span<const EvalValue> a) -> EvalValue {
        auto fn = ev.primitives().lookup(target);
        if (!fn)
            return make_primitive_error(ev.string_heap_, ev.error_values_,
                                        std::string("orch verb: missing ") + target,
                                        ev.primitive_error_counter_ptr());
        return (*fn)(a);
    };
    add("orch:spawn",
        [alias](std::span<const EvalValue> a) -> EvalValue { return alias("fiber:spawn", a); });
    add("orch:send",
        [alias](std::span<const EvalValue> a) -> EvalValue { return alias("channel:send", a); });
    add("orch:recv",
        [alias](std::span<const EvalValue> a) -> EvalValue { return alias("channel:recv", a); });
    add("orch:join",
        [alias](std::span<const EvalValue> a) -> EvalValue { return alias("fiber:join", a); });
    add("orch:cancel",
        [alias](std::span<const EvalValue> a) -> EvalValue { return alias("fiber:cancel", a); });
}
} // namespace aura::compiler::primitives_detail
