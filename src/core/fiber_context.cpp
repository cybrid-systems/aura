#include "core/scale_constants.hh"
// fiber_context.cpp — Issue #4716: fiber-local evaluator execution context.
//
// The pointer the running thread caches is the ONLY thread_local here; the
// Context itself belongs to the fiber and is passed by pointer, so a
// push/pop pair (or a lock frame) can never straddle two workers.

#include "core/fiber_context.hh"
#include "core/ownership.hh" // #4936 gsl::owner

import std;


namespace aura::core::fiber_ctx {

thread_local Context* t_ctx_cur = nullptr;
thread_local Context* t_ctx_plain_view = nullptr;

namespace {

    // Plain-thread fallback. Created lazily per thread and never destroyed
    // early. A raw thread_local pointer is NOT destroyed at thread exit, so
    // every CLI thread-backend fiber body (one std::thread each) used to
    // leak one Context (~0.5 KB per fiber:spawn). PlainContextOwner deletes
    // it when the thread exits and clears the cached pointers that may
    // still name it.
    thread_local gsl::owner<Context*> t_ctx_plain = nullptr;


    // Nested attach stack (a fiber body may drive another fiber).
    thread_local std::vector<Context*> t_ctx_prev;

    // Issue #5527: one shared attach/detach line bounced between every
    // worker on each yield+resume. Each thread owns a cache line. The
    // getter sums the slots, so a same-thread attach is visible to the
    // next getter call (the #4716 exact +1 check).
    struct alignas(::aura::scale::kBits64) CtxCountSlot {
        std::atomic<std::uint64_t> attach{0};
        std::atomic<std::uint64_t> detach{0};
    };
    constexpr int kCtxCountSlots = 128;
    CtxCountSlot g_ctx_slots[kCtxCountSlots];
    std::atomic<std::uint32_t> g_ctx_slot_next{0};
    thread_local int t_ctx_slot = -1;

    int ctx_count_slot() noexcept {
        if (t_ctx_slot < 0) {
            const auto id = g_ctx_slot_next.fetch_add(1, std::memory_order_relaxed);
            t_ctx_slot = static_cast<int>(id % static_cast<std::uint32_t>(kCtxCountSlots));
        }
        return t_ctx_slot;
    }

    std::uint64_t sum_ctx_slot(bool detach) noexcept {
        std::uint64_t n = 0;
        for (const auto& slot : g_ctx_slots)
            n += (detach ? slot.detach : slot.attach).load(std::memory_order_relaxed);
        return n;
    }

    std::atomic<std::uint64_t> g_ctx_plain_total{0};
    std::atomic<std::uint64_t> g_ctx_plain_freed_total{0};

    struct PlainContextOwner : ::aura::core::NoCopy {
        ~PlainContextOwner() {
            gsl::owner<Context*> c = t_ctx_plain;
            if (!c)
                return;
            if (t_ctx_cur == c)
                t_ctx_cur = nullptr;
            t_ctx_plain_view = nullptr;
            t_ctx_plain = nullptr;
            delete c;
            g_ctx_plain_freed_total.fetch_add(1, std::memory_order_relaxed);
        }
    };
    thread_local PlainContextOwner t_ctx_plain_owner;

} // namespace

Context* plain_context() noexcept {
    if (!t_ctx_plain) {
        t_ctx_plain = new (std::nothrow) Context();
        if (t_ctx_plain) {
            // odr-use the owner so its destructor is registered for this
            // thread (a thread_local with a non-trivial destructor is only
            // constructed on first use).
            (void)&t_ctx_plain_owner;
            g_ctx_plain_total.fetch_add(1, std::memory_order_relaxed);
            // The emergency fallback below is never cached: a later access
            // retries the per-thread allocation.
            t_ctx_plain_view = t_ctx_plain;
        }
    }
    if (!t_ctx_plain) {
        // Allocation failure: a static per-function fallback keeps the
        // accessor total (never returns null) at the cost of sharing one
        // context across threads for the failure window.
        static Context s_ctx_emergency;
        return &s_ctx_emergency;
    }
    return t_ctx_plain;
}

// #4936: the C ABI hands the Context out as an opaque handle. Ownership is a
// std::unique_ptr on both sides of the boundary; the handle is released to the
// caller here and re-adopted by aura_fiber_ctx_destroy.
extern "C" Context* aura_fiber_ctx_create(std::uint64_t owner_fiber) noexcept {
    std::unique_ptr<Context> ctx{new (std::nothrow) Context()};
    if (!ctx)
        return nullptr;
    ctx->owner_fiber = owner_fiber;
    return ctx.release();
}

extern "C" void aura_fiber_ctx_destroy(Context* ctx) noexcept {
    if (!ctx)
        return;
    // Defensive: never leave a dangling cached pointer behind (a fiber
    // destroyed while parked never detaches).
    if (t_ctx_cur == ctx) {
        if (!t_ctx_prev.empty()) {
            t_ctx_cur = t_ctx_prev.back();
            t_ctx_prev.pop_back();
        } else {
            t_ctx_cur = nullptr;
        }
    }
    const std::unique_ptr<Context> owned{ctx}; // frees on return
}

extern "C" void aura_fiber_ctx_attach(Context* ctx) noexcept {
    t_ctx_prev.push_back(t_ctx_cur);
    t_ctx_cur = ctx;
    g_ctx_slots[ctx_count_slot()].attach.fetch_add(1, std::memory_order_relaxed);
}

extern "C" Context* aura_fiber_ctx_detach() noexcept {
    Context* ctx = t_ctx_cur;
    if (!t_ctx_prev.empty()) {
        t_ctx_cur = t_ctx_prev.back();
        t_ctx_prev.pop_back();
    } else {
        t_ctx_cur = nullptr;
    }
    if (ctx)
        g_ctx_slots[ctx_count_slot()].detach.fetch_add(1, std::memory_order_relaxed);
    return ctx;
}

// Issue #4716: the #3617 evaluator-identity mirror (core/gc_hooks.h,
// which keeps its no-STL contract through this C face).
extern "C" void* aura_fiber_eval_identity_get() noexcept {
    return active().eval_identity;
}

extern "C" void aura_fiber_eval_identity_set(void* id) noexcept {
    active().eval_identity = id;
}

extern "C" std::uint64_t aura_fiber_ctx_attach_total() noexcept {
    return sum_ctx_slot(false);
}

extern "C" std::uint64_t aura_fiber_ctx_detach_total() noexcept {
    return sum_ctx_slot(true);
}

// Issue #4716 stress/AC probes: mirror lock()/unlock() frame bookkeeping
// on the active context's stack (no mutex), so a test can yield while
// "holding" a frame.
extern "C" void aura_fiber_ctx_treg_push_probe(const void* tag) noexcept {
    Context& c = active();
    if (c.treg_top >= kTregLockFrameCap)
        return;
    c.treg_frames[c.treg_top++] = TregLockFrame{tag, 1, 0};
}

extern "C" void aura_fiber_ctx_treg_pop_probe(const void* tag) noexcept {
    Context& c = active();
    for (int i = c.treg_top - 1; i >= 0; --i) {
        if (c.treg_frames[i].lock == tag) {
            for (int j = i; j < c.treg_top - 1; ++j)
                c.treg_frames[j] = c.treg_frames[j + 1];
            --c.treg_top;
            return;
        }
    }
}

extern "C" int aura_fiber_ctx_treg_depth_probe() noexcept {
    return active().treg_top;
}

extern "C" std::uint64_t aura_fiber_ctx_plain_total() noexcept {
    return g_ctx_plain_total.load(std::memory_order_relaxed);
}

extern "C" std::uint64_t aura_fiber_ctx_plain_live() noexcept {
    return g_ctx_plain_total.load(std::memory_order_relaxed) -
           g_ctx_plain_freed_total.load(std::memory_order_relaxed);
}

} // namespace aura::core::fiber_ctx
