// fiber_context.hh — Issue #4716: fiber-local evaluator execution context.
//
// Several evaluator/TLS items are not per-thread caches: they describe the
// execution context of the body that is currently running (an active
// IRInterpreter, the outermost Guard's evaluator identity, the macro-hygiene
// depth/limits of the running expand, the recursive TypeRegistry lock stack,
// the resource-quota tenant, the CLI body lock, pipeline cascade roots and
// the PCV checkpoint depth). A fiber that yields inside one of those regions
// parks its ucontext and may be resumed on another worker thread, so a
// thread_local strands (or corrupts) the value.
//
// The fix mirrors #4713's tree-walker root segment: ONE Context per fiber,
// created at spawn, and a thread_local CACHED POINTER to the segment the
// thread is running (swapped in Fiber::resume, out when control returns to
// the worker). Every access goes through active(), which falls back to a
// per-thread plain Context when no fiber is attached, so plain (non-fiber)
// threads keep exact thread_local semantics.
//
// Only the pointer is thread_local; the values never move between threads,
// so a push/pop pair can never straddle two workers (#4716 stress AC).

#ifndef AURA_CORE_FIBER_CONTEXT_HH
#define AURA_CORE_FIBER_CONTEXT_HH

#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <string>
#include <vector>

namespace aura::core::fiber_ctx {

// Recursive TypeRegistry lock stack (#4404). Moved here from type_impl.cpp
// so a fiber's frames live in its own Context.
inline constexpr int kTregLockFrameCap = 8;

struct TregLockFrame {
    const void* lock = nullptr;
    int unique_depth = 0;
    int shared_skip = 0;
    // Issue #5533: nested shared holds of this lock. The outer acquire
    // takes the mutex once; inner readers only bump this counter.
    int shared_depth = 0;
};

// Issue #6197: fixed-capacity inline stack (no heap allocation on the hot
// per-fiber execution path). Used by Context::yield_hook_stack.
template <class T, std::size_t N> class SmallStack {
public:
    [[nodiscard]] bool push(T* value) noexcept {
        if (size_ >= N)
            return false;
        slots_[size_++] = value;
        return true;
    }
    [[nodiscard]] bool erase(T* value) noexcept {
        for (std::size_t i = size_; i > 0; --i) {
            if (slots_[i - 1] == value) {
                for (std::size_t j = i - 1; j + 1 < size_; ++j)
                    slots_[j] = slots_[j + 1];
                --size_;
                return true;
            }
        }
        return false;
    }
    [[nodiscard]] T* top() const noexcept { return size_ == 0 ? nullptr : slots_[size_ - 1]; }
    [[nodiscard]] std::size_t size() const noexcept { return size_; }

private:
    T* slots_[N]{};
    std::size_t size_ = 0;
};

// Issue #6197: nested-safe RAII save/restore slot. Stores the slot address
// and previous value; a re-entrant inner scope restores the outer value.
template <class T> class ScopedTlsSlot {
public:
    ScopedTlsSlot(T& slot, T value) noexcept
        : slot_(&slot)
        , previous_(slot) {
        slot = value;
    }
    ~ScopedTlsSlot() noexcept { *slot_ = previous_; }
    ScopedTlsSlot(const ScopedTlsSlot&) = delete;
    ScopedTlsSlot& operator=(const ScopedTlsSlot&) = delete;
    ScopedTlsSlot(ScopedTlsSlot&&) = delete;
    ScopedTlsSlot& operator=(ScopedTlsSlot&&) = delete;

private:
    T* slot_;
    T previous_;
};

// One execution context per fiber (or per plain thread via the fallback).
// The field comments name the thread_local each one replaced.
//
// Issue #5805: the field ORDER is layout-critical. Members are grouped by
// alignment (8-byte pointers/size_t/uint64/shared_ptr/string/records first,
// then 4-byte, then 2-byte, then the bools), so the struct carries only the
// padding clang-analyzer-optin.performance.Padding considers optimal. A new
// member appended at the end of a mismatched group costs 7 padding bytes per
// bool-before-pointer and pushes `src/core/fiber_context.hh|Padding` past the
// clang-tidy baseline. Put new members in the group matching their alignment
// (and keep the nested TcoReuseState definition above its use). This replaces
// the b6ebbf780 NOLINTNEXTLINE suppression: the layout no longer needs it.
struct Context {
    // Public fields form the fiber Context ABI.
    // NOLINTBEGIN(misc-non-private-member-variables-in-classes)
    // --- 8-byte aligned: pointers, 64-bit scalars, shared_ptr, string ---
    // IRInterpreter::t_active_ — the interpreter that owns the running frame
    // set (#4600 / #4617 deopt resume).
    void* ir_active = nullptr;
    // gc_hooks::g_current_eval_identity — outermost Guard evaluator identity
    // (#3617; arena per-eval last-proof slots).
    void* eval_identity = nullptr;
    // macro_expansion.cpp: inner expand checkpoint head + hygiene depth and
    // the per-expand MacroSelfEvo policy mirrors (#2023 / #2243 / #2806).
    void* macro_inner_ckpt = nullptr;
    // resource_quota::t_quota_tenant (#3049 / #3668).
    std::uint64_t quota_tenant = 0;
    // Issue #6335: current MutationBoundary region key (0 = global / SingleWriter).
    std::uint64_t mutation_region_key = 0;
    // evaluator_primitives_messaging.cpp: scoped CLI body lock (#4054).
    void* cli_body_lock = nullptr;
    // lowering_impl.cpp: #4681 call-slot scratch (lower-call scoped).
    const void* lower_call_slot_cells = nullptr;
    void* lower_call_slot_hits = nullptr;
    // Issue #4717 (P4 keystone of #4707): per-body evaluator execution
    // state. These were Evaluator members, so two fiber bodies driving one
    // Evaluator clobbered each other's self-TCO frame-reuse stamp and
    // counted each other's eval depth. They describe the RUNNING BODY, not
    // the shared code/IR/heap, so they belong to the fiber Context.
    std::size_t eval_depth = 0;
    std::size_t last_gc_temp_eval_depth = 0;
    std::size_t last_auto_gc_eval_depth = 0;
    // Issue #4717: file-mode outermost-eval bookkeeping (#4465/#4471) and the
    // nested try-body depth (#4456). All three are per-body execution state;
    // they used to be shared Evaluator members.
    const void* file_diag_root_flat = nullptr;
    // Issue #4717: the pool/flat the body's intern lookups are bound to.
    // The intern TABLES are shared read-mostly data (#4719); which pool they
    // are currently keyed for is per-body execution state.
    const void* sym_intern_pool = nullptr;
    std::uint64_t intern_pool_gen = 0;
    const void* float_intern_flat = nullptr;
    // Issue #6021: per-pool SymId intern caches, owned by the Evaluator's
    // pool-keyed map and kept alive by these shared pointers while a body
    // runs (a pool switch no longer clears one global table under a mutex).
    std::shared_ptr<void> string_intern_cache;
    std::shared_ptr<void> keyword_intern_cache;
    std::shared_ptr<void> float_intern_cache;
    // Per-fiber GC root list (compiler/gc_roots.hh Rooted/RootSpan). The list
    // follows this fiber across worker migration; its destructor unregisters it
    // from GlobalRootSlotRegistry when the fiber context is destroyed.
    std::shared_ptr<void> gc_root_list;
    // Observability: owning fiber id (0 = plain thread fallback).
    std::uint64_t owner_fiber = 0;
    // Issue #4717: the #4599 name-resolution memo (#NameResEntry, keyed by
    // node id) is a per-body cache: two bodies writing/reading one vector
    // raced. Type-erased so this core header stays compiler-type free; the
    // evaluator installs a typed deleter.
    std::shared_ptr<void> name_res_cache;
    // Issue #4717: #4595 let-binding kind memo, also node-id keyed and
    // per-body for the same reason.
    std::shared_ptr<void> let_bind_kind_cache;
    // dirty_propagation.ixx: pipeline cascade roots for this drain.
    std::vector<std::uint32_t> cascade_roots;
    // Issue #5819: package frames past the inline package_stack. Empty
    // until a body goes deeper than kPackageInlineFrames; grows one
    // kPackageSpillChunk segment at a time, so only a segment boundary
    // allocates. See package_frame_at / Evaluator::push_package_frame.
    std::vector<std::uint16_t> package_spill;
    // Issue #4717 step 2: the one-line Soft rebind bracket
    // (Evaluator::arm/disarm_rebind_light_path) describes the running body.
    // As Evaluator members, two bodies clobbered each other's arm/disarm
    // and focus; they live here now (fiber-local, plain-thread fallback
    // preserves the old per-thread semantics).
    std::string rebind_light_focus;
    // Issue #4599 self-TCO frame reuse, one stamp per running body.
    struct TcoReuseState {
        bool live = false;
        std::uint64_t cid = 0;
        const void* env = nullptr;
        std::uint32_t n = 0;
        std::uint64_t bridge = 0;
        std::uint64_t defuse = 0;
        std::uint64_t env_gen = 0;
        std::uint32_t syms[8] = {};
        // Issue #5740: per-body observability counters live in the same
        // context as TCO, avoiding a second thread-local lookup per body.
        std::uint64_t hotpath_calls = 0;
        std::uint32_t mem_sample_counter = 0;
    };
    TcoReuseState tco;
    // type_impl.cpp: recursive TypeRegistry lock stack (#4404).
    TregLockFrame treg_frames[kTregLockFrameCap];
    // Issue #6197: per-fiber yield-hook evaluator stack (inline, no heap).
    SmallStack<void, 4> yield_hook_stack;
    // Issue #6197: fiber-local park/reclaim state (was thread_local).
    void* tw_park_fiber_set = nullptr;
    // Issue #6197: named-let stack-pointer accelerators (was thread_local).
    const void* tls_invar_p = nullptr;
    const void* tls_vecref_p = nullptr;
    const void* tls_extcall_p = nullptr;
    void* tls_extcall_counter = nullptr;
    // evaluator_eval_flat.cpp: legacy defmacro argument frames (#4775). The
    // LegacyMacroFrameGuard is held across the macro template eval_flat, which
    // can suspend and migrate the fiber, so the frames follow the fiber.
    struct LegacyMacroFrameRef {
        const void* env = nullptr;
        const void* params = nullptr;
    };
    std::vector<LegacyMacroFrameRef> legacy_macro_frames;
    // compiler/service.ixx: eval / exec mutex publication for blocking waits
    // (#4711 / #4717). The publish scopes span the whole eval, which can park
    // and resume the fiber on another worker, and the wait hooks run around
    // that park, so this state follows the fiber rather than the OS thread.
    void* eval_wait_mtx = nullptr;
    int eval_wait_depth = 0;
    bool eval_wait_exec_released = false;
    struct EvalWaitExecHold {
        void* m = nullptr;
        int depth = 0;
    };
    std::vector<EvalWaitExecHold> eval_wait_exec_holds;

    // --- 4-byte aligned ---
    // macro_expansion.cpp: hygiene depth + per-expand MacroSelfEvo limits
    // (#2023 / #2243 / #2806).
    int macro_depth = 0;
    int macro_effective_max_depth = 0;
    std::uint32_t macro_max_gensym_map = 0;
    std::uint32_t macro_max_violations = 0;
    // type_impl.cpp: top of the recursive TypeRegistry lock stack (#4404).
    int treg_top = 0;
    // persistent_child_vector.hh: live MutationCheckpoint depth (#3233).
    std::uint32_t pcv_checkpoint_live = 0;
    // Issue #4717: file-mode diagnostic root / resume position.
    std::uint32_t file_diag_root_id = 0;
    std::uint32_t file_resume_line = 0;
    std::uint32_t file_resume_column = 0;
    std::uint32_t file_resume_file_id = 0;
    // Issue #4717: nested try-body depth (#4456), per-body.
    int try_body_depth = 0;
    // Issue #6197: plain park depth and named-let accelerator lengths.
    int tw_plain_park_depth = 0;
    int tw_park_outer_code = 0;
    int tls_invar_n = 0;
    int tls_vecref_n = 0;
    int tls_extcall_n = 0;
    // evaluator_eval_flat.cpp: FloatLocalArmGuard arm stack (#4524). The guard
    // is held across argument evaluation, which can suspend and migrate the
    // fiber, so the stack follows the fiber instead of the OS thread.
    std::uint32_t float_local_arm_depth = 0;
    std::uint32_t float_local_arm_nodes[16] = {};

    // --- 2-byte aligned ---
    // Issue #5700: package-capability frames of the running body (per
    // fiber, so spawned bodies never share one stack).
    // Issue #5819: the first kPackageInlineFrames frames live inline (the
    // hot path never allocates); deeper frames go to package_spill. The
    // depth limit is the Evaluator's (default 4096, configurable). Read
    // and write frames only through package_frame_at / package_store_next
    // below (free functions: Context stays a plain aggregate).
    static constexpr std::uint16_t kPackageInlineFrames = 64;
    static constexpr std::size_t kPackageSpillChunk = 256;
    std::uint16_t package_depth = 0;
    std::uint16_t package_stack[kPackageInlineFrames]{};

    // --- 1-byte: bools (packed together, no trailing hole) ---
    bool macro_allow_rest_hygiene = true;
    bool macro_force_hygienic = false;
    // Issue #4842: this execution context was spawned from inside an orch
    // agent body (fiber:spawn, either backend). The parent body holds the
    // per-Evaluator agent apply gate for its whole lifetime, so a nested
    // scope/agent spawn from here must inherit the same gate waiver the
    // parent body got -- otherwise the child queues on the gate and the
    // parent's join waits out its full :timeout-ms. Per-context (not
    // thread_local) so it follows a scheduler fiber across a steal.
    bool orch_body_inherited = false;
    // Issue #5140: the --serve-async-bench face runs the whole bench script as
    // the top-level program on one fiber body. That body still owns file-mode
    // diagnostics (one located error with a snippet, like --load); only nested
    // bodies spawned from it are excluded (#5064). Set by the bench entry on
    // its own context, so it follows that body across a steal.
    bool file_diag_in_fiber_body = false;
    bool rebind_light_path = false;
    bool rebind_light_cascaded = false;
    bool rebind_light_stamped = false;
    // Issue #5147: a real mutate:rebind drops native code for the define and
    // its called_by cone only. It must not bump the process bridge epoch
    // (that walk marks every captured JIT function stale).
    bool rebind_precise_deopt = false;
    // Issue #5147: commit_panic_checkpoint bumps the process bridge and the
    // AOT table epoch on every successful mutate. A rebind sets this so that
    // commit is not a second global deopt. Consumed by the commit.
    bool rebind_skip_bridge_bump = false;
    // Issue #6197: per-fiber plain park/reclaim flags.
    bool tw_plain_parked = false;
    bool tw_plain_body_parked = false;
    bool budget_force_reclaim = false;
    // NOLINTEND(misc-non-private-member-variables-in-classes)
};

// Issue #5819: package frame accessors over the inline package_stack and
// the package_spill segments of one Context.
[[nodiscard]] inline std::uint16_t package_frame_at(const Context& ctx,
                                                    std::uint16_t index) noexcept {
    if (index < Context::kPackageInlineFrames)
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index)
        return ctx.package_stack[index];
    return ctx.package_spill[index - Context::kPackageInlineFrames];
}

inline void set_package_frame_at(Context& ctx, std::uint16_t index,
                                 std::uint16_t frame_id) noexcept {
    if (index < Context::kPackageInlineFrames)
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index)
        ctx.package_stack[index] = frame_id;
    else
        ctx.package_spill[index - Context::kPackageInlineFrames] = frame_id;
}

[[nodiscard]] inline std::uint16_t package_top(const Context& ctx) noexcept {
    return ctx.package_depth == 0
               ? 0
               : package_frame_at(ctx, static_cast<std::uint16_t>(ctx.package_depth - 1));
}

// Store frame_id at package_depth. False only when a new spill segment could
// not be allocated (the caller fails closed).
[[nodiscard]] inline bool package_store_next(Context& ctx, std::uint16_t frame_id) noexcept {
    if (ctx.package_depth < Context::kPackageInlineFrames) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index)
        ctx.package_stack[ctx.package_depth] = frame_id;
        return true;
    }
    const std::size_t spill_index = ctx.package_depth - Context::kPackageInlineFrames;
    if (spill_index >= ctx.package_spill.size()) {
        try {
            ctx.package_spill.resize(ctx.package_spill.size() + Context::kPackageSpillChunk);
        } catch (const std::bad_alloc&) {
            return false;
        }
    }
    ctx.package_spill[spill_index] = frame_id;
    return true;
}

// Issue #4716: the running fiber's context, or nullptr on a plain thread.
// Defined in fiber_context.cpp — ONE definition process-wide (a header
// thread_local would be duplicated per module TU under GCC module linkage,
// which is exactly the split that would make the swap invisible).
extern thread_local Context* t_ctx_cur;

// Issue #5838: non-owning view of this thread's plain fallback once it
// exists (PlainContextOwner clears it at thread exit). The owner stays the
// cold path below; this is only the cached answer it already computed.
extern thread_local Context* t_ctx_plain_view;

// Cold path: this thread's plain (non-fiber) fallback context.
Context* plain_context() noexcept;

// Issue #4716: hot-path accessor. The cached-pointer load is the whole cost
// on a fiber thread. Issue #5838: off-fiber (the CLI main thread) it used
// to call out to plain_context() on every access (~100 per interpreted
// call); now a second cached load answers it and only the first access on
// a thread takes the call.
inline Context& active() noexcept {
    if (Context* c = t_ctx_cur)
        return *c;
    if (Context* c = t_ctx_plain_view)
        return *c;
    return *plain_context();
}

// Migration-safe accessor for code that runs after a suspension point
// (Fiber::yield, eval_flat, offload await) in the same function that already
// read TLS before suspending: [[gnu::noinline]] forces a fresh TLS-base load
// (tpidr_el0 / %fs) on the resumed worker thread instead of reusing a cached
// register from the pre-migration worker.
[[gnu::noinline]] inline Context& active_fresh() noexcept {
    return active();
}

extern "C" {
// Create/destroy a fiber's context. create() returns nullptr on OOM (the
// fiber then runs on the plain fallback — degraded, never crashes).
Context* aura_fiber_ctx_create(std::uint64_t owner_fiber) noexcept;
void aura_fiber_ctx_destroy(Context* ctx) noexcept;
// Install the fiber's context on the running thread (Fiber::resume) and
// drop it when control returns to the worker. Nested attaches restore the
// previous pointer, mirroring aura_tw_roots_attach/detach.
void aura_fiber_ctx_attach(Context* ctx) noexcept;
Context* aura_fiber_ctx_detach() noexcept;
// Issue #4716 observability: attaches + fiber switches, and how many plain
// threads ever needed the fallback (proves the fallback path still runs).
std::uint64_t aura_fiber_ctx_attach_total() noexcept;
std::uint64_t aura_fiber_ctx_detach_total() noexcept;
std::uint64_t aura_fiber_ctx_plain_total() noexcept;
// Plain fallbacks still alive (created minus freed at thread exit). Before
// the thread-exit owner a thread-backend fiber leaked one each.
std::uint64_t aura_fiber_ctx_plain_live() noexcept;
// Issue #4716 stress/AC probes. These operate on the SAME storage the
// production paths use (treg_frames/treg_top is exactly what
// TypeRegistry::TypeRegistryLock::lock/unlock push and pop), without taking
// the registry mutex, so a test can hold a "lock frame" across a simulated
// yield and prove a sibling context cannot see it.
void aura_fiber_ctx_treg_push_probe(const void* tag) noexcept;
void aura_fiber_ctx_treg_pop_probe(const void* tag) noexcept;
int aura_fiber_ctx_treg_depth_probe() noexcept;
}

} // namespace aura::core::fiber_ctx

#endif // AURA_CORE_FIBER_CONTEXT_HH
