#include "core/scale_constants.hh"
// runtime_ssot.cpp — SSOT definitions for shared runtime globals used by
// both libaura_test_objects.so (evaluator / IR) and the light/full JIT SOs.
//
// Same class of bug as g_tl_arena (see tl_arena_tls.cpp): when the
// definition lives only in aura_jit_runtime.cpp (JIT SOs), aura_test_objects
// has an undefined data symbol that x86_64 glibc refuses to resolve from a
// later-loaded DSO at load time:
//   symbol lookup error: libaura_test_objects.so: undefined symbol: g_pair_slots
// (aarch64 often still resolved via the executable NEEDED list).
//
// Declarations live in runtime_shared.h. This TU is compiled into
// libaura_tl_arena.so (runtime SSOT shared object; name kept for DT_NEEDED
// stability) so aura_test_objects NEEDED-links the provider first.

#include "core/escape_analysis.hh"
#include "core/region_heap.hh"
#include "core/cpp26_contract_stats.h"
#include "core/runtime_config.hh"
#include "core/atomic_fence_port.h"
#include "core/gc_hooks.h" // Issue #6198: safepoint-exit retired-hash hook
#include <contracts>
#include "runtime_shared.h"
#include "gc_card_table.hh"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#if defined(__unix__) || defined(__APPLE__)
#include <sys/mman.h>
#endif
#include "core/ownership.hh" // #4936 c_alloc / c_free

import std;

// Issue #6008: single process-wide recursive mutex for the g_hash_tables
// registry family (implemented in this shared SSOT object so evaluator,
// GC and JIT runtime all lock the identical instance).
std::recursive_mutex& aura_hash_registry_mutex() noexcept {
    // Intentionally leaked: runtime teardown can still reach the registry
    // after static destructor order.
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    static auto* mutex = new std::recursive_mutex();
    return *mutex;
}

std::recursive_mutex& aura_hash_shard_mutex(std::size_t hidx) noexcept {
    struct alignas(::aura::scale::kBits64) ShardMu {
        std::recursive_mutex mu;
    };
    static constexpr std::size_t kHashShardCount = 64;
    static std::array<ShardMu, kHashShardCount> shards;
    return shards.at(hidx & (kHashShardCount - 1)).mu;
}

// JIT runtime registers the real lock/top-cell clearer. Null when JIT
// SOs are not loaded — ~CompilerService still resolves this symbol from
// libaura_tl_arena.so (never a weak stub in test_objects).
static std::atomic<void (*)(void*)> g_eval_runtime_hook_clearer{nullptr};

extern "C" void aura_register_evaluator_runtime_hook_clearer(void (*fn)(void*)) {
    g_eval_runtime_hook_clearer.store(fn, std::memory_order_release);
}

extern "C" void aura_clear_evaluator_runtime_hooks(void* user) {
    if (auto fn = g_eval_runtime_hook_clearer.load(std::memory_order_acquire))
        fn(user);
}

// ── Pair storage (JIT runtime + evaluator car/cdr fallback) ──
// Issue #898: fixed directory of segments. A segment is never relocated.
// 1024 slots × 65536 segments = 2^26 pairs. The directory is 512KB of
// atomics, zero-initialized, and does not grow.
namespace {
constexpr std::size_t kPairSegSlots = 1024;
constexpr std::size_t kPairMaxSegs = 1u << 16;

struct alignas(::aura::scale::kFourK) PairSegment {
    std::atomic<PairSlot*> slots[kPairSegSlots];
    std::atomic<std::uint64_t> tenants[kPairSegSlots];
    PairSegment() {
        for (std::size_t i = 0; i < kPairSegSlots; ++i) {
            slots[i].store(nullptr, std::memory_order_relaxed);
            tenants[i].store(0, std::memory_order_relaxed);
        }
    }
};

std::atomic<PairSegment*>* pair_seg_dir() {
    static std::atomic<PairSegment*> table[kPairMaxSegs];
    return table;
}

PairSegment* pair_segment(std::size_t id, bool create) {
    const std::size_t seg_index = id / kPairSegSlots;
    if (seg_index >= kPairMaxSegs)
        return nullptr;
    std::atomic<PairSegment*>& cell = pair_seg_dir()[seg_index];
    if (PairSegment* existing = cell.load(std::memory_order_acquire))
        return existing;
    if (!create)
        return nullptr;
    struct PairSegmentDeleter {
        void operator()(PairSegment* p) const noexcept {
            if (p == nullptr)
                return;
#if defined(__unix__) || defined(__APPLE__)
            ::munmap(p, sizeof(PairSegment));
#else
            delete p;
#endif
        }
    };
    PairSegment* raw_seg = nullptr;
#if defined(__unix__) || defined(__APPLE__)
    void* mapped = ::mmap(nullptr, sizeof(PairSegment), PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapped == MAP_FAILED)
        return nullptr;
    raw_seg = static_cast<PairSegment*>(mapped);
#else
    raw_seg = new (std::nothrow) PairSegment();
    if (raw_seg == nullptr)
        return nullptr;
#endif
    std::unique_ptr<PairSegment, PairSegmentDeleter> fresh(raw_seg);
    PairSegment* expected = nullptr;
    if (cell.compare_exchange_strong(expected, fresh.get(), std::memory_order_release,
                                     std::memory_order_acquire))
        return fresh.release(); // the directory owns it for the process lifetime
    return expected;
}

// Thread-local cons slabs (#898). Linked once so process exit can free
// them without a per-cons vector push under the workspace write lock.
// Fixed-size slot array: a flexible array member is not ISO C++ and
// test_ir builds with -Wpedantic -Werror.
constexpr std::size_t kPairSlabBytes = 16384; // 4 x 4 KiB OS pages
constexpr std::uint32_t kPairSlabCap = 1020;  // 1020 * 16 B + 64 B header = 16384 B
constexpr std::uint64_t kPairSlabMagic = 0x4155524150534C42ull;
struct alignas(::aura::scale::kFourK) PairSlab {
    std::uint64_t magic{kPairSlabMagic};
    std::uint32_t cap{kPairSlabCap};
    std::uint32_t free_count{0};
    std::array<std::uint64_t, 6> reserved{};
    PairSlot slots[kPairSlabCap];
};
static_assert(sizeof(PairSlab) == kPairSlabBytes,
              "PairSlab must be exact 4 OS pages for mmap/munmap RSS return");
static_assert(offsetof(PairSlab, slots) == ::aura::scale::kBits64,
              "PairSlab header must be 64 bytes");
static_assert(sizeof(PairSegment) == 16384 && alignof(PairSegment) == ::aura::scale::kFourK,
              "PairSegment must be exact 4 OS pages for THP-safe page return");
struct PairSlabDeleter {
    void operator()(PairSlab* s) const noexcept {
        if (s == nullptr)
            return;
#if defined(__unix__) || defined(__APPLE__)
        ::munmap(s, sizeof(PairSlab));
#else
        delete s;
#endif
    }
};
using PairSlabPtr = std::unique_ptr<PairSlab, PairSlabDeleter>;
std::mutex g_pair_slabs_mtx;
std::vector<PairSlabPtr> g_pair_slabs;
std::atomic<std::uint64_t> g_pair_slab_publishes{0};

struct TlsPairBump {
    PairSlab* slab = nullptr;
    std::uint32_t used = 0;
};
thread_local TlsPairBump tls_pair_bump{};

// One shared fetch_add per cons does not scale: 8 threads on one cache
// line were slower than a single thread (~0.06× aggregate). Claim a
// segment-sized run (1024) so the cons hot path pays that atomic once
// per batch. Unpublished ids in the run stay nullptr; readers treat
// them as absent. clear() bumps the epoch so a thread drops a stale run
// instead of republishing into the pre-reset index space.
constexpr std::uint64_t kPairIdBatch = 1024;
std::atomic<std::uint64_t> g_pair_claim_epoch{1};

struct TlsPairIds {
    std::uint64_t next = 0;
    std::uint64_t end = 0;
    std::uint64_t epoch = 0;
};
thread_local TlsPairIds tls_pair_ids{};
} // namespace

PairSlotTable g_pair_slots;

// Issue #4571 (L2): inline car/cdr reads dir[id >> 10]->slots[id & 1023]
// with two acquire loads (aura_jit.cpp emit_l2_pair_field). These asserts
// pin the layout that lowering hard-codes (kL2PairSegSlots/kL2PairMaxSegs).
static_assert(kPairSegSlots == ::aura::scale::kOneK &&
                  kPairMaxSegs == (1u << ::aura::scale::kBits16),
              "#4571: aura_jit.cpp kL2PairSegSlots / kL2PairMaxSegs drift");
static_assert(offsetof(PairSegment, slots) == 0, "#4571: PairSegment::slots must lead");
static_assert(sizeof(std::atomic<PairSlot*>) == sizeof(PairSlot*) &&
                  std::atomic<PairSlot*>::is_always_lock_free,
              "#4571: inline load needs a plain-pointer atomic cell");
static_assert(sizeof(std::atomic<PairSegment*>) == sizeof(PairSegment*),
              "#4571: directory cell is a plain pointer");
static_assert(offsetof(PairSlot, car) == 0 && offsetof(PairSlot, cdr) == 8,
              "#4571: inline car/cdr field offsets");

extern "C" void* aura_pair_seg_dir_base() {
    return static_cast<void*>(pair_seg_dir());
}

// Issue #5636: bytes obtained for pair segments, cons slabs, and owned
// slots. The directory walk is a snapshot; cons itself is unchanged.
extern "C" std::uint64_t aura_pair_storage_bytes() noexcept {
    std::uint64_t bytes = 0;
    std::atomic<PairSegment*>* dir = pair_seg_dir();
    for (std::size_t i = 0; i < kPairMaxSegs; ++i) {
        if (dir[i].load(std::memory_order_relaxed) != nullptr)
            bytes += sizeof(PairSegment);
    }
    {
        std::scoped_lock<std::mutex> slab_lock(g_pair_slabs_mtx);
        bytes += static_cast<std::uint64_t>(g_pair_slabs.size()) * sizeof(PairSlab);
    }
    std::scoped_lock<std::mutex> lock(g_owned_pair_slots_mtx);
    bytes += static_cast<std::uint64_t>(g_owned_pair_slots_.capacity()) * sizeof(PairSlot*);
    bytes += static_cast<std::uint64_t>(g_owned_pair_slots_.size()) * sizeof(PairSlot);
    return bytes;
}

// IR MakePair mirror still records one malloc per interpreter cons.
// Arena slots and JIT slabs are not listed here.
//
// Issue #4755: process-global storage, process-global lock. See the note on
// the declaration in runtime_shared.h: the evaluator workspace hook is not
// a process-wide exclusion (single bound Evaluator, and a write acquisition
// adopts a shared hold), so two fiber bodies could push_back here at once.
std::vector<PairSlot*> g_owned_pair_slots_;
std::mutex g_owned_pair_slots_mtx;

// Issue #4747 (application face): how many BODIES are inside an IR drain right
// now, process-wide.
//
// An IR drain keeps its live values in IRInterpreter::call_stack_ / cell_heap_ /
// linear_heap_ / the const caches, and publishes them only through
// ir_inflight::g_providers, which is THREAD-LOCAL. A file-heap reclaim started
// from a sibling fiber's interpreter therefore cannot mark another body's IR
// locals, args or cells, and frees them: the sibling reads Void / () back (the
// #4747 "expected Int, got Void" face, now silent because the app's guard rail
// just sees an empty guard list). The existing stand-down counts only PLAIN
// tree-walkers (#2738 / e5ba83aad); a CLI/serve fiber body is a fiber-owned
// segment, so the count is 0 for it and the sweep proceeds.
//
// A collector that cannot certify a live body must stand down (the #2738 rule);
// this counter is the certification input for the IR-body class, together with
// the drain depth so the sweeping body never counts itself.
// The count is owned by the IRInterpreter that is draining (one instance per
// define), NOT by the thread: a body can yield inside IR and resume on another
// worker (#4716), so a thread-local depth would leak a body that migrated. The
// sweeping interpreter subtracts its own instance.
std::atomic<int> g_ir_active_drains{0};

extern "C" int aura_ir_active_drains_total() noexcept {
    // Issue #4791: seq_cst, the sweep half of the drain-begin handshake below.
    return g_ir_active_drains.load(std::memory_order_seq_cst);
}

// Issue #4791: the drain-begin half of the #4768 sweep gate. Defined with the
// gate further down; forward-declared here so the drain count can use it.
extern "C" void aura_gc_sweep_gate_wait_for_body() noexcept;

extern "C" void aura_ir_drain_begin() noexcept {
    // Issue #4791: a serve-scheduled body is NOT counted by
    // aura_fiber_body_enter (only the CLI thread backend is); its only
    // stand-down input is this drain count. Publishing it was check-then-act
    // from the sweep's side: a sweep that had already asserted the gate and
    // read the count could not see a drain that began after the read, and the
    // body then minted into slots that sweep released (#4791: held list
    // spliced / sibling mint harvested with SIMULTANEOUS spawn). Same Dekker
    // shape as the body counter: publish (seq_cst) BEFORE testing the gate,
    // and wait a gate that is held out. Either the sweep's read sees this
    // drain (and stands down) or this drain sees the sweep (and waits until
    // its release is done).
    g_ir_active_drains.fetch_add(1, std::memory_order_seq_cst);
    aura_gc_sweep_gate_wait_for_body();
}

extern "C" void aura_ir_drain_end() noexcept {
    g_ir_active_drains.fetch_sub(1, std::memory_order_acq_rel);
}

// Issue #4768: AURA_GC_RECLAIM_OFF is the control-arm knob for the file-heap
// sweeps. It used to gate ONLY the IR-side sweep, so a "destructive GC off"
// arm still ran the tree-walker sweep and every experiment that read the knob
// as "collector off" (including #4768's own original premise) measured a
// process in which half the collector was still running. BOTH sweeps now
// consult it, and each one counts the sweep it disarmed. The pair is the
// probe: a control arm that reads (query:reclaim-off-skips-ir/-tw) can prove both
// halves were skipped instead of inferring it from one half's silence.
//
// The counters are bumped only when the sweep had ALREADY passed its
// allocation trigger and its stand-down checks - i.e. when the sweep would
// have run but for the knob. A plain counter-at-entry would be satisfied by
// unrelated stand-downs and prove nothing.
std::atomic<std::uint64_t> g_gc_reclaim_off_skips_ir{0};
std::atomic<std::uint64_t> g_gc_reclaim_off_skips_tw{0};

extern "C" void aura_gc_reclaim_off_note_ir_skip() noexcept {
    g_gc_reclaim_off_skips_ir.fetch_add(1, std::memory_order_relaxed);
}

extern "C" void aura_gc_reclaim_off_note_tw_skip() noexcept {
    g_gc_reclaim_off_skips_tw.fetch_add(1, std::memory_order_relaxed);
}

extern "C" std::uint64_t aura_gc_reclaim_off_skips_ir_total() noexcept {
    return g_gc_reclaim_off_skips_ir.load(std::memory_order_relaxed);
}

extern "C" std::uint64_t aura_gc_reclaim_off_skips_tw_total() noexcept {
    return g_gc_reclaim_off_skips_tw.load(std::memory_order_relaxed);
}

// Issue #4768: the quiescence gate for the file-heap sweeps.
//
// The stand-down counters decide whether a sweep may run, but a fiber body can
// START between that decision and the release. It then mints into slots the
// mark never saw - a fresh closure, or a reused pair/vector index - and the
// release frees them underneath the body ("invalid closure: eval_flat",
// "expected Int, got Pair"). The gate closes the window in both directions:
// a sweep asserts it BEFORE it reads the counters, and a body asserts its own
// liveness BEFORE it tests the gate. With seq_cst on both sides either the
// sweep sees the body (and stands down) or the body sees the sweep (and waits
// it out); both being missed is excluded by the total order.
//
// The counters are process-wide: an Evaluator is shared by every fiber body,
// and the file heap is one heap. The thread-local depth lets a body's own
// thread exclude itself from "other bodies" (its own values are roots of the
// sweep it runs).
std::atomic<int> g_fiber_bodies_running{0};
std::atomic<bool> g_file_heap_sweep_active{false};
// Issue #5729: a sweep that stood down because another body/walker was not
// certifiable leaves this process-global request. The next walker that finds
// itself alone retries even when its own allocation window is below the
// trigger, so a fiber's garbage is not stranded behind a sibling loop that
// only does arithmetic (the original #5729 repro). One flag, not a table:
// it carries no object ownership and is cleared by the sweep that serves it.
std::atomic<bool> g_gc_pending_reclaim{false};
namespace {
thread_local int t_fiber_body_depth = 0;
// Issue #5274: this body is inside a certified park (aura_fiber_body_park).
thread_local int t_fiber_body_parked = 0;
thread_local bool t_sweep_gate_owner = false;
// Issue #5761: bodies a tree-walker collector cannot certify right now.
// A CLI std::thread body stays in this count for the whole walk (#4768).
// Entering the plain walker is not enough: the body's JIT frames are not
// in that segment, and treating the walk as certified let a sibling sweep
// free hashes the body still probed (hash-ref key missing). A parked body
// drops out — aura_fiber_body_park publishes the segment first, and that
// is the state the accept-side collection is allowed to mark (#5761).
// g_fiber_bodies_running keeps its meaning for every other reader; only the
// tree-walker stand-down reads this narrower count.
std::atomic<int> g_fiber_bodies_uncertified{0};
thread_local bool t_fiber_body_walk_certified = false;
thread_local bool t_fiber_body_uncertified = false;
} // namespace

extern "C" void aura_gc_note_pending_reclaim() noexcept {
    // The stand-down paths can call this on every node while a sibling walks.
    // Once the flag is set, keep the shared line read-only instead of taking
    // it for an exclusive store on each retry.
    if (!g_gc_pending_reclaim.load(std::memory_order_relaxed))
        g_gc_pending_reclaim.store(true, std::memory_order_release);
}

extern "C" bool aura_gc_pending_reclaim() noexcept {
    return g_gc_pending_reclaim.load(std::memory_order_acquire);
}

extern "C" void aura_gc_clear_pending_reclaim() noexcept {
    g_gc_pending_reclaim.store(false, std::memory_order_release);
}

extern "C" bool aura_gc_sweep_try_begin() noexcept {
    if (t_sweep_gate_owner)
        return false; // nested sweep on the owning thread
    bool expected = false;
    if (!g_file_heap_sweep_active.compare_exchange_strong(expected, true,
                                                          std::memory_order_seq_cst))
        return false; // another thread owns the sweep
    t_sweep_gate_owner = true;
    return true;
}

extern "C" void aura_gc_sweep_end() noexcept {
    if (!t_sweep_gate_owner)
        return;
    t_sweep_gate_owner = false;
    g_file_heap_sweep_active.store(false, std::memory_order_seq_cst);
}

// Issue #5722 soak probe: a sweep gate that stays asserted is a collector
// that entered a slice and never returned; the body counts say whether a
// sibling was uncertifiable instead.
extern "C" bool aura_gc_sweep_gate_active_probe() noexcept {
    return g_file_heap_sweep_active.load(std::memory_order_acquire);
}

extern "C" int aura_fiber_bodies_running_probe() noexcept {
    return g_fiber_bodies_running.load(std::memory_order_acquire);
}

extern "C" int aura_fiber_bodies_uncertified_probe() noexcept {
    return g_fiber_bodies_uncertified.load(std::memory_order_acquire);
}

// Issue #5715: process-wide SATB write-barrier state for incremental tri-color GC.
// Issue #5736: writers load g_aura_gc_barrier_flags once. The SATB bit is set
// only while g_aura_gc_satb_active is non-zero; the arena bit is set only
// while at least one request-arena frame is live.
std::atomic<std::uint32_t> g_aura_gc_satb_active{0};
std::atomic<std::uint32_t> g_aura_gc_barrier_flags{0};
std::atomic<std::uint32_t> g_aura_gc_card_active{0};
namespace {
std::mutex g_aura_gc_barrier_arena_mtx;
std::uint32_t g_aura_gc_barrier_arena_depth = 0;
} // namespace

extern "C" void aura_gc_barrier_note_arena_push() noexcept {
    std::scoped_lock lock(g_aura_gc_barrier_arena_mtx);
    if (g_aura_gc_barrier_arena_depth++ == 0)
        g_aura_gc_barrier_flags.fetch_or(kAuraGcBarrierArena, std::memory_order_release);
}

extern "C" void aura_gc_barrier_note_arena_pop() noexcept {
    std::scoped_lock lock(g_aura_gc_barrier_arena_mtx);
    if (g_aura_gc_barrier_arena_depth == 0)
        return;
    if (--g_aura_gc_barrier_arena_depth == 0) {
        g_aura_gc_barrier_flags.fetch_and(static_cast<std::uint32_t>(~kAuraGcBarrierArena),
                                          std::memory_order_release);
    }
}
namespace {
std::mutex g_aura_gc_satb_mtx;
std::vector<std::int64_t> g_aura_gc_satb_buf;
} // namespace

// Issue #5736: measurement-only force bit (see runtime_shared.h).
std::atomic<bool> g_aura_gc_barrier_force_satb{false};

extern "C" void aura_gc_satb_record_slow(std::int64_t raw_val) noexcept {
    if (g_aura_gc_satb_active.load(std::memory_order_acquire) == 0)
        return;
    try {
        std::scoped_lock lock(g_aura_gc_satb_mtx);
        if (g_aura_gc_satb_active.load(std::memory_order_relaxed) != 0)
            g_aura_gc_satb_buf.push_back(raw_val);
    } catch (...) {
        // [SILENCE-PRIM-#5715] noexcept SATB barrier: a failed push drops
        // this record; the cycle keeps the old value conservatively instead
        // of terminating the C ABI caller.
    }
}

extern "C" void aura_gc_satb_drain(std::vector<std::int64_t>& out) {
    std::scoped_lock lock(g_aura_gc_satb_mtx);
    if (g_aura_gc_satb_buf.empty())
        return;
    out.insert(out.end(), g_aura_gc_satb_buf.begin(), g_aura_gc_satb_buf.end());
    g_aura_gc_satb_buf.clear();
}

// Issue #5744 / #6088: lock-free deduplicated remembered set for JIT/C-ABI
// hash mutations and sharded value buffers for JIT cell/pair mutations when
// kAuraGcBarrierCard is armed.
namespace {
constexpr std::size_t kCardValShards = 16;
struct alignas(::aura::scale::kBits64) CardValShard {
    std::mutex mtx;
    std::vector<std::int64_t> vals;
};
aura::compiler::StickyCardTable<0> g_aura_gc_jit_hash_cards;
std::mutex g_aura_gc_jit_hash_overflow_mtx;
std::vector<std::size_t> g_aura_gc_jit_hash_overflow;
std::array<CardValShard, kCardValShards> g_aura_gc_card_val_shards;
std::atomic<std::size_t> g_aura_gc_card_shard_rr{0};

std::size_t card_val_shard_index() noexcept {
    thread_local const std::size_t idx =
        g_aura_gc_card_shard_rr.fetch_add(1, std::memory_order_relaxed) & (kCardValShards - 1);
    return idx;
}
} // namespace

extern "C" void aura_gc_card_record_hash(std::size_t hash_idx) noexcept {
    if (g_aura_gc_card_active.load(std::memory_order_acquire) == 0)
        return;
    // Lock-free 1-bit-per-hash-table dedup (zero mutex, zero atomic RMW once dirty).
    (void)g_aura_gc_jit_hash_cards.mark_dirty(hash_idx);
    if (g_aura_gc_jit_hash_cards.overflowed()) [[unlikely]] {
        try {
            std::scoped_lock lock(g_aura_gc_jit_hash_overflow_mtx);
            if (g_aura_gc_card_active.load(std::memory_order_relaxed) != 0)
                g_aura_gc_jit_hash_overflow.push_back(hash_idx);
        } catch (...) {
            // [SILENCE-PRIM-#5744] noexcept card barrier for C-ABI mutators.
        }
    }
}

extern "C" void aura_gc_card_record_val(std::int64_t raw_val) noexcept {
    if (gc_raw_is_no_pointer_imm(raw_val))
        return;
    if (g_aura_gc_card_active.load(std::memory_order_acquire) == 0)
        return;
    try {
        auto& shard = g_aura_gc_card_val_shards.at(card_val_shard_index());
        std::scoped_lock lock(shard.mtx);
        if (g_aura_gc_card_active.load(std::memory_order_relaxed) != 0)
            shard.vals.push_back(raw_val);
    } catch (...) {
        // [SILENCE-PRIM-#5744] noexcept card barrier for C-ABI mutators.
    }
}

extern "C" void aura_gc_card_drain_hashes(std::vector<std::size_t>& out) {
    if (g_aura_gc_jit_hash_cards.has_dirty()) {
        g_aura_gc_jit_hash_cards.drain_dirty_cards([&](std::size_t hidx) { out.push_back(hidx); });
    }
    if (g_aura_gc_jit_hash_cards.overflowed()) [[unlikely]] {
        std::scoped_lock lock(g_aura_gc_jit_hash_overflow_mtx);
        if (!g_aura_gc_jit_hash_overflow.empty()) {
            out.insert(out.end(), g_aura_gc_jit_hash_overflow.begin(),
                       g_aura_gc_jit_hash_overflow.end());
            g_aura_gc_jit_hash_overflow.clear();
        }
        g_aura_gc_jit_hash_cards.clear_all();
    }
}

extern "C" void aura_gc_card_drain_vals(std::vector<std::int64_t>& out) {
    for (auto& shard : g_aura_gc_card_val_shards) {
        std::scoped_lock lock(shard.mtx);
        if (shard.vals.empty())
            continue;
        out.insert(out.end(), shard.vals.begin(), shard.vals.end());
        shard.vals.clear();
    }
}

// Issue #5739: scheduler-cooperative incremental GC hook (yield & worker-idle).
std::atomic<bool> g_aura_gc_sched_work_pending{false};
namespace {
using GcSchedStepFn = bool (*)(int mode, std::uint64_t budget_us) noexcept;
using GcSchedIdleReclaimFn = bool (*)() noexcept;
std::atomic<GcSchedStepFn> g_aura_gc_sched_step_hook{nullptr};
std::atomic<GcSchedIdleReclaimFn> g_aura_gc_sched_idle_reclaim_hook{nullptr};
} // namespace

extern "C" void aura_gc_set_scheduler_step_hook(GcSchedStepFn fn) noexcept {
    g_aura_gc_sched_step_hook.store(fn, std::memory_order_release);
}

extern "C" void aura_gc_set_scheduler_idle_reclaim_hook(GcSchedIdleReclaimFn fn) noexcept {
    g_aura_gc_sched_idle_reclaim_hook.store(fn, std::memory_order_release);
}

extern "C" bool aura_gc_scheduler_idle_reclaim() noexcept {
    auto fn = g_aura_gc_sched_idle_reclaim_hook.load(std::memory_order_acquire);
    if (!fn)
        return false;
    return fn();
}

extern "C" void aura_gc_set_scheduler_work_pending(bool pending) noexcept {
    g_aura_gc_sched_work_pending.store(pending, std::memory_order_release);
}

extern "C" bool aura_gc_scheduler_step(int mode, std::uint64_t budget_us) noexcept {
    if (!g_aura_gc_sched_work_pending.load(std::memory_order_acquire))
        return false;
    auto fn = g_aura_gc_sched_step_hook.load(std::memory_order_acquire);
    if (!fn)
        return false;
    return fn(mode, budget_us);
}

// Issue #4791: how often a body start (body enter or IR drain begin) found a
// sweep holding the gate - i.e. how often the check-then-act window was hit.
// Before #4791 a drain begin in this state minted straight under the release.
std::atomic<std::uint64_t> g_gc_sweep_gate_body_hits{0};
// Issue #4791: how many of those hits actually waited the sweep out (0 under
// the AURA_GC_GATE_DRAIN_NOWAIT control arm for the drain half).
std::atomic<std::uint64_t> g_gc_sweep_gate_body_waits{0};

// Issue #4791: the walker safepoint (evaluator_eval_flat.cpp). Weak: this TU
// also links into units without the tree walker.
extern "C" void aura_tw_safepoint() noexcept __attribute__((weak));

namespace {
// Issue #4791: the measurement control arm. AURA_GC_GATE_DRAIN_NOWAIT=1 keeps
// the drain begin publishing but makes it NOT wait a held gate - the pre-#4791
// behaviour - so a single binary can show the window being hit and the
// corruption it causes. Read once; a test flips it through
// aura_gc_sweep_gate_set_drain_nowait.
std::atomic<int> g_gate_drain_nowait{-1};
bool gate_drain_nowait() noexcept {
    int v = g_gate_drain_nowait.load(std::memory_order_relaxed);
    if (v < 0) {
        const char* e = ::aura::config::raw(::aura::config::Key::AURA_GC_GATE_DRAIN_NOWAIT);
        v = (e != nullptr && *e != 0 && *e != '0') ? 1 : 0;
        g_gate_drain_nowait.store(v, std::memory_order_relaxed);
    }
    return v != 0;
}

void gate_wait_held_sweep(bool may_skip) noexcept {
    // A sweep owner never waits on its own gate (a native finalizer inside a
    // sweep may re-enter Aura and start a body); that path is covered by the
    // newborn bounds instead.
    if (t_sweep_gate_owner || !g_file_heap_sweep_active.load(std::memory_order_seq_cst))
        return;
    g_gc_sweep_gate_body_hits.fetch_add(1, std::memory_order_relaxed);
    if (may_skip && gate_drain_nowait())
        return;
    g_gc_sweep_gate_body_waits.fetch_add(1, std::memory_order_relaxed);
    while (g_file_heap_sweep_active.load(std::memory_order_seq_cst)) {
        // The sweep may be a tree-walker collector waiting (bounded) for this
        // body's attached fiber segment to park. A waiting body is between
        // frames, so park it instead of letting that collector time out.
        if (aura_tw_safepoint != nullptr)
            aura_tw_safepoint();
        std::this_thread::yield();
    }
}
} // namespace

extern "C" void aura_gc_sweep_gate_wait_for_body() noexcept {
    gate_wait_held_sweep(/*may_skip=*/true);
}

extern "C" std::uint64_t aura_gc_sweep_gate_body_hits_total() noexcept {
    return g_gc_sweep_gate_body_hits.load(std::memory_order_relaxed);
}

extern "C" std::uint64_t aura_gc_sweep_gate_body_waits_total() noexcept {
    return g_gc_sweep_gate_body_waits.load(std::memory_order_relaxed);
}

extern "C" void aura_gc_sweep_gate_set_drain_nowait(int on) noexcept {
    g_gate_drain_nowait.store(on != 0 ? 1 : 0, std::memory_order_relaxed);
}

// Issue #4758: CLI fiber:spawn constructs the std::thread, and that thread
// mallocs (stack bootstrap, the permit) before aura_fiber_body_enter. A
// parent sweep in that gap — including the #4474 empty-freelist cycle
// finish, which runs on the spawner because no body is counted yet — frees
// under the new thread and corrupts the heap (StaleWorkspace, a torn node
// tag, or SIGSEGV in malloc). The spawner publishes this counter BEFORE
// std::thread, with the same Dekker shape as body enter: increment, then
// wait out a sweep that already holds the gate. The child drops it only
// after body enter, so the two counters overlap instead of leaving a gap.
std::atomic<int> g_fiber_spawn_starting{0};

extern "C" void aura_fiber_spawn_starting_begin() noexcept {
    g_fiber_spawn_starting.fetch_add(1, std::memory_order_seq_cst);
    gate_wait_held_sweep(/*may_skip=*/false);
}

extern "C" void aura_fiber_spawn_starting_end() noexcept {
    int cur = g_fiber_spawn_starting.load(std::memory_order_seq_cst);
    while (cur > 0 &&
           !g_fiber_spawn_starting.compare_exchange_weak(cur, cur - 1, std::memory_order_seq_cst)) {
    }
}

extern "C" int aura_fiber_spawn_starting() noexcept {
    return g_fiber_spawn_starting.load(std::memory_order_seq_cst);
}

namespace {
// Issue #5761: re-derive this thread's contribution to the uncertified count.
// Becoming uncertified increments BEFORE the caller hands anything back to
// unrooted C++ (a collector that starts afterwards stands down on the count);
// becoming certified decrements only after the walk-entry handshake.
bool fiber_body_sync_uncertified() noexcept {
    const bool want = t_fiber_body_depth > 0 && !t_fiber_body_walk_certified;
    if (want == t_fiber_body_uncertified)
        return false;
    t_fiber_body_uncertified = want;
    if (want)
        g_fiber_bodies_uncertified.fetch_add(1, std::memory_order_seq_cst);
    else
        g_fiber_bodies_uncertified.fetch_sub(1, std::memory_order_seq_cst);
    return want;
}
} // namespace

extern "C" void aura_fiber_body_enter() noexcept {
    g_fiber_bodies_running.fetch_add(1, std::memory_order_seq_cst);
    ++t_fiber_body_depth;
    (void)fiber_body_sync_uncertified();
    // A sweep that asserted the gate before this body incremented has already
    // (or is about to) read the counters and will not see this body: wait for
    // it instead of minting under its release.
    gate_wait_held_sweep(/*may_skip=*/false);
}

extern "C" void aura_fiber_body_exit() noexcept {
    if (t_fiber_body_depth > 0)
        --t_fiber_body_depth;
    (void)fiber_body_sync_uncertified();
    g_fiber_bodies_running.fetch_sub(1, std::memory_order_seq_cst);
}

extern "C" int aura_fiber_bodies_running_other() noexcept {
    const int self = t_fiber_body_depth > 0 ? 1 : 0;
    return g_fiber_bodies_running.load(std::memory_order_seq_cst) - self;
}

// Issue #5761: the tree-walker stand-down. Other bodies that are neither a
// certified walking segment nor parked in a blocking wait (a parked body is
// walking, hence already certified). The collector's own body is excluded.
extern "C" int aura_fiber_bodies_uncertified_other() noexcept {
    const int self = t_fiber_body_uncertified ? 1 : 0;
    return g_fiber_bodies_uncertified.load(std::memory_order_seq_cst) - self;
}

// Issue #5761: the plain walker of this thread entered (on=1, after the #5754
// handshake) or is about to leave (on=0, frames already empty, plain_walking
// still set) the tree-walker. Leaving: count the body as uncertified first,
// then wait out a sweep that already passed its stand-down read WITHOUT
// parking: the walker's return value is held only in C++ now, so this segment
// must not be certified empty under it. Such a sweep is waiting for this
// segment to park and gives up after its bounded STW budget.
//
// Issue #4768: a running CLI body does not take the on=1 path. Its JIT
// frames are not roots of the plain segment, so certifying it at walk
// entry dropped the stand-down and the sibling sweep freed live hashes.
// on=0 still runs, so a body that parked (and was certified there) cannot
// stay certified once it leaves the walker.
extern "C" void aura_fiber_body_walk_certify(int on) noexcept {
    if (on != 0 && t_fiber_body_depth > 0 && t_fiber_body_parked == 0)
        return;
    t_fiber_body_walk_certified = on != 0;
    if (!fiber_body_sync_uncertified())
        return;
    if (t_sweep_gate_owner)
        return;
    while (g_file_heap_sweep_active.load(std::memory_order_seq_cst))
        std::this_thread::yield();
}

extern "C" bool aura_gc_current_body_counted() noexcept {
    return t_fiber_body_depth == 1 && t_fiber_body_parked == 0;
}

// Issue #5274: a body that BLOCKS in a primitive wait is certifiably parked —
// its tree-walker segment is published quiescent (tw_plain_park.h) and this
// counter stops claiming it as uncertifiable for that span. The body counter
// exists to cover a body whose live roots no collector can mark (#4768); a
// parked body's roots ARE markable through the segment registry, so keeping it
// in the count only froze every sweep for the lifetime of a long-lived
// --serve-async game (RSS ~850 MB, ~0.4-1.5 s per outermost mutate).
//
// The pair is asserted on the body's own thread, so t_fiber_body_depth needs
// no extra atomicity; a nested park keeps the outermost one authoritative
// (the caller collapses them). Release increments FIRST and then waits out a
// held sweep: a sweep that starts after the increment stands down on the
// counter, and one that already decided to mark this body is waited out before
// the segment is handed back to the owner.
extern "C" int aura_fiber_body_park() noexcept {
    if (t_fiber_body_depth <= 0 || t_fiber_body_parked != 0)
        return 0;
    // Parked before the certify call: walk_certify refuses a running body,
    // and the plain-park bracket has already published the segment.
    t_fiber_body_parked = 1;
    g_fiber_bodies_running.fetch_sub(1, std::memory_order_seq_cst);
    // Issue #5761: the accept-side collection may mark this segment now.
    // The running body stayed uncertified (#4768); the park is the point
    // its roots are stable.
    aura_fiber_body_walk_certify(1);
    return 1;
}

extern "C" void aura_fiber_body_unpark() noexcept {
    // Uncertify while t_fiber_body_parked is still set, so walk_certify
    // does not take the running-body refusal. A sweep that already passed
    // its stand-down read is waited out before the walker resumes.
    aura_fiber_body_walk_certify(0);
    g_fiber_bodies_running.fetch_add(1, std::memory_order_seq_cst);
    t_fiber_body_parked = 0;
    gate_wait_held_sweep(/*may_skip=*/false);
}

// Issue #5274: the same wait for a plain walker that is NOT a body (the CLI /
// serve main thread blocked in accept / recv). AURA_GC_GATE_DRAIN_NOWAIT is a
// measurement arm for a different window (#4791); a parked walker may not skip
// this fence, or it resumes under a release that already marked its segment.
extern "C" void aura_gc_sweep_wait_parked_walker() noexcept {
    gate_wait_held_sweep(/*may_skip=*/false);
}

// Issue #4057: owner-principal stamps parallel to g_pair_slots — same SSOT
// placement so the evaluator partition TUs and the JIT SOs share one table
// (a definition living only in aura_jit_runtime.cpp would repeat the
// g_pair_slots undefined-symbol load-order failure this TU exists for).
PairTenantTable g_pair_slot_tenants;

// Issue #5518/#5631: JIT cons ids get their own range, above the evaluator's
// pairs_ index space. The evaluator sweep only looks at ids below
// pairs_.size(), so it can never void a JIT pair; the mark can classify an id
// by range alone. 1<<24 leaves the evaluator room for a multi-round
// serve-IR cons churn (#4747 mints ~1.2e6 pairs per round; unscoped ids
// are not recycled until process reset) without colliding with JIT ids.
// The base is derived from the configured cap so a small test cap still
// leaves a usable JIT range: 1<<24 normally, else a quarter of the cap.
static std::uint64_t pair_jit_base();
static std::atomic<std::uint64_t> g_pair_jit_water{pair_jit_base()};

extern "C" std::uint64_t aura_pair_jit_base() {
    return pair_jit_base();
}

extern "C" std::uint64_t aura_pair_jit_high_water() {
    return g_pair_jit_water.load(std::memory_order_acquire);
}

namespace {
struct JitPairClaim {
    std::uint64_t next = 0;
    std::uint64_t end = 0;
    std::uint64_t epoch = 0;
};
thread_local JitPairClaim tls_jit_pair_ids;
} // namespace

PairSlot* PairSlotTable::operator[](std::size_t id) {
    // Issue #5518: below the JIT base every directory cell is addressable
    // (the evaluator's pairs_ index is the id; a cell may simply be empty).
    // Above it, only ids actually claimed.
    const std::uint64_t jw = g_pair_jit_water.load(std::memory_order_acquire);
    if (id >= pair_jit_base() && id >= jw)
        return nullptr;
    PairSegment* seg = pair_segment(id, /*create=*/false);
    if (!seg)
        return nullptr;
    return seg->slots[id % kPairSegSlots].load(std::memory_order_acquire);
}

std::size_t PairSlotTable::size() const {
    // Issue #5518: readers use size() as the upper bound for BOTH id ranges
    // (evaluator pairs below the base, JIT pairs above it). Returning only
    // the low cursor made every evaluator-side car/cdr/set-car! reject a
    // live JIT pair as out of bounds (the OSR-resume face of #5631).
    const std::uint64_t low = high_water_.load(std::memory_order_acquire);
    const std::uint64_t jw = g_pair_jit_water.load(std::memory_order_acquire);
    return static_cast<std::size_t>(std::max(low, jw));
}

std::atomic<std::uint64_t> g_pair_capacity_exhausted{0};

// Issue #5518: the pair id space is a fixed 2^26 directory and nothing frees
// an id, so a long-running JIT/AOT process eventually hits the cap. The old
// path returned fixnum 0 from cons (a silent data corruption). Fail loudly
// instead, and let AURA_PAIR_MAX_IDS shrink the cap for tests.
static std::uint64_t pair_id_limit() {
    static const std::uint64_t limit = [] {
        std::uint64_t cap = static_cast<std::uint64_t>(kPairMaxSegs) * kPairSegSlots;
        if (const char* e = std::getenv("AURA_PAIR_MAX_IDS")) {
            const unsigned long long n = std::strtoull(e, nullptr, 10);
            if (n > 0 && n < cap)
                cap = n;
        }
        return cap;
    }();
    return limit;
}

static std::uint64_t pair_jit_base() {
    static const std::uint64_t base = [] {
        // Issue #6133: PairHeap's evaluator id space is 2^25 slots; the JIT
        // range must start above it so a large evaluator pair heap can never
        // collide with JIT ids. Small capped test tables still split 3/4 - 1/4.
        constexpr std::uint64_t kEvaluatorPairMax = 1ull << 25;
        const std::uint64_t limit = pair_id_limit();
        if (limit >= 2 * kEvaluatorPairMax)
            return kEvaluatorPairMax;
        return limit / 4;
    }();
    return base;
}

static void note_pair_capacity_exhausted() noexcept {
    const std::uint64_t n = g_pair_capacity_exhausted.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n == 1) {
        std::fprintf(stderr, "aura: resource exhausted: pair heap capacity exhausted; "
                             "cons returns an explicit error value (#5518/#6133)\n");
    }
}


// ── Issue #5518 phase 2 / #6131: JIT slot roots ───────────────────────
// A root-mode JIT frame mirrors every tagged slot value into one contiguous
// array and pushes it here for the life of the call. The evaluator mark
// scans the chain, so a pair held only by a native frame survives a
// collection (#5631).
//
// Issue #6131: when nesting exceeds the inline 256-frame fast buffer, the
// cold overflow path records global visibility counters + a rate-limited
// first-overflow warning and spills frames into per-context overflow_recs
// (keeping exact scanning and reclamation active). If spill allocation fails
// (or conservative mode is forced), the context enters conservative fallback
// (retaining all live pairs) until depth unwinds back to <= kPairRootMax,
// automatically restoring exact reclamation with no sticky disable.
namespace {
constexpr std::uint32_t kPairRootMax = 256;

template <typename Cb>
concept PairRootScanCallback = requires(Cb cb, std::int64_t raw, void* ud) {
    { cb(raw, ud) } -> std::same_as<void>;
};

struct PairRootRec {
    const std::int64_t* slots;
    std::uint32_t count;
};

// Issue #5518 / #6131: the root chain is per EXECUTION CONTEXT, not per
// thread. A fiber carries its own context so a migrate between workers keeps
// push/pop balanced; the binder (Fiber::resume / trampoline) points TLS at
// it. The no-fiber path (interpreter, main thread) uses a lazily registered
// TLS fallback.
// Invariant: depth <= kPairRootMax => overflow_recs.empty() &&
// unrecorded_overflow == 0; depth > kPairRootMax => depth == kPairRootMax +
// overflow_recs.size() + unrecorded_overflow.
struct PairRootCtx {
    PairRootRec recs[kPairRootMax];
    std::uint32_t depth = 0;
    std::uint32_t unrecorded_overflow = 0;
    bool registered = false;
    std::vector<PairRootRec> overflow_recs;
    // Issue #6140: explicit return-value root handle bridging the JIT
    // epilogue (root frame pop) and the caller storing the returned value.
    // Replaces the old one-cycle string-pool sweep grace.
    std::atomic<std::int64_t> return_root{0};
};

thread_local PairRootCtx t_pair_roots_thread;
thread_local PairRootCtx* t_pair_roots_cur = nullptr;

std::mutex g_pair_roots_reg_mtx;
std::vector<PairRootCtx*> g_pair_roots_registered;

// Issue #6131: global overflow visibility counters.
std::atomic<std::uint64_t> g_pair_roots_overflow_total{0};
std::atomic<std::uint32_t> g_pair_roots_last_overflow_depth{0};
std::atomic<std::uint32_t> g_pair_roots_max_overflow_depth{0};
std::atomic<std::uint64_t> g_pair_roots_conservative_fallbacks_total{0};
std::atomic<std::uint32_t> g_pair_roots_force_conservative_test{0};
// Issue #6161: lock-free emptiness probe for the cons GC seam. The slow
// registry scan only runs while some context is actually in unrecorded
// overflow; the hot path pays one relaxed-counter read.
std::atomic<std::uint32_t> g_pair_roots_unrecorded_total{0};

void update_max_overflow_depth(std::uint32_t depth) noexcept {
    std::uint32_t cur = g_pair_roots_max_overflow_depth.load(std::memory_order_relaxed);
    while (depth > cur && !g_pair_roots_max_overflow_depth.compare_exchange_weak(
                              cur, depth, std::memory_order_relaxed, std::memory_order_relaxed)) {
    }
}

void roots_register(PairRootCtx* c) {
    if (!c || c->registered)
        return;
    std::scoped_lock lock(g_pair_roots_reg_mtx);
    if (!c->registered) {
        g_pair_roots_registered.push_back(c);
        c->registered = true;
    }
}

void roots_unregister(PairRootCtx* c) {
    if (!c)
        return;
    std::scoped_lock lock(g_pair_roots_reg_mtx);
    if (!c->registered)
        return;
    auto it = std::find(g_pair_roots_registered.begin(), g_pair_roots_registered.end(), c);
    if (it != g_pair_roots_registered.end())
        g_pair_roots_registered.erase(it);
    c->registered = false;
}

// Deregister the fallback at thread exit: a stale pointer would be scanned.
struct ThreadRootGuard {
    ~ThreadRootGuard() {
        contract_assert(t_pair_roots_thread.depth == 0);
        roots_unregister(&t_pair_roots_thread);
    }
};
thread_local ThreadRootGuard t_pair_roots_guard;

PairRootCtx* roots_ctx() {
    if (t_pair_roots_cur)
        return t_pair_roots_cur;
    roots_register(&t_pair_roots_thread);
    // Cache the thread fallback in the TLS cursor. Leaving it null made every
    // later push/pop on the no-fiber path re-enter the fallback, and at -O2
    // that path calls __tls_init (another __tls_get_addr) on each access.
    // The unbound hot path then sat near the AC5 50 ns/op budget and failed
    // issue-farm under CI load. Fiber resume still overwrites the cursor and
    // clears it back to null on yield, which re-caches the fallback once.
    t_pair_roots_cur = &t_pair_roots_thread;
    return t_pair_roots_cur;
}

template <PairRootScanCallback Cb> void scan_ctx_records(const PairRootCtx& c, Cb cb, void* ud) {
    const std::uint32_t inline_n = c.depth < kPairRootMax ? c.depth : kPairRootMax;
    for (std::uint32_t i = 0; i < inline_n; ++i) {
        const PairRootRec& rec = c.recs[i];
        for (std::uint32_t j = 0; j < rec.count; ++j)
            cb(rec.slots[j], ud);
    }
    for (const PairRootRec& rec : c.overflow_recs) {
        for (std::uint32_t j = 0; j < rec.count; ++j)
            cb(rec.slots[j], ud);
    }
    const std::int64_t ret = c.return_root.load(std::memory_order_acquire);
    if (ret != 0)
        cb(ret, ud);
}

template <PairRootScanCallback Cb>
[[gnu::noinline]] void scan_jit_pairs_conservatively(Cb cb, void* ud) {
    const std::uint64_t jit_base = aura_pair_jit_base();
    const std::uint64_t high_water = aura_pair_jit_high_water();
    for (std::uint64_t id = jit_base; id < high_water; ++id) {
        if (g_pair_slots[static_cast<std::size_t>(id)] != nullptr) {
            cb(static_cast<std::int64_t>((id << 6) | 1u), ud);
        }
    }
}

[[gnu::noinline]] void push_overflow_cold(PairRootCtx* c, const std::int64_t* slots,
                                          std::uint32_t count) {
    std::uint32_t new_depth = 0;
    {
        std::scoped_lock lock(g_pair_roots_reg_mtx);
        new_depth = c->depth + 1;
        const bool force_conservative =
            g_pair_roots_force_conservative_test.load(std::memory_order_relaxed) != 0;
        bool spilled = false;
        if (!force_conservative && c->unrecorded_overflow == 0) {
            try {
                c->overflow_recs.push_back(PairRootRec{slots, count});
                spilled = true;
            } catch (const std::bad_alloc&) {
                spilled = false;
            }
        }
        if (!spilled) {
            ++c->unrecorded_overflow;
            g_pair_roots_unrecorded_total.fetch_add(1, std::memory_order_release);
            g_pair_roots_conservative_fallbacks_total.fetch_add(1, std::memory_order_relaxed);
        }
        c->depth = new_depth;
    }
    const std::uint64_t prev = g_pair_roots_overflow_total.fetch_add(1, std::memory_order_relaxed);
    g_pair_roots_last_overflow_depth.store(new_depth, std::memory_order_relaxed);
    update_max_overflow_depth(new_depth);
    if (prev == 0) {
        std::fprintf(stderr,
                     "aura: warning: JIT pair root stack overflowed inline capacity (%u) "
                     "at depth=%u; activating overflow root tracking / conservative fallback "
                     "(#6131)\n",
                     kPairRootMax, new_depth);
    }
}

[[gnu::noinline]] void pop_overflow_cold(PairRootCtx* c) {
    std::scoped_lock lock(g_pair_roots_reg_mtx);
    contract_assert(c->depth > kPairRootMax);
    if (c->unrecorded_overflow > 0) {
        --c->unrecorded_overflow;
        g_pair_roots_unrecorded_total.fetch_sub(1, std::memory_order_release);
    } else if (!c->overflow_recs.empty()) {
        c->overflow_recs.pop_back();
    }
    --c->depth;
}

std::atomic<void (*)()> g_pair_gc_hook{nullptr};
std::atomic<void (*)()> g_pair_gc_inc_hook{nullptr};
std::atomic<std::uint32_t> g_pair_gc_running{0};
} // namespace

extern "C" void* aura_pair_roots_ctx_new() {
    auto* c = new PairRootCtx();
    roots_register(c);
    return c;
}

extern "C" void aura_pair_roots_ctx_free(void* ctx) {
    auto* c = static_cast<PairRootCtx*>(ctx);
    if (!c)
        return;
    contract_assert(c->depth == 0);
    roots_unregister(c);
    delete c;
}

extern "C" void aura_pair_roots_bind(void* ctx) {
    t_pair_roots_cur = static_cast<PairRootCtx*>(ctx);
}
// Issue #6140: JIT epilogue return-value root handle. The return value is
// published into the owning execution context's root slot before the JIT
// frame root record is popped; mark/sweep therefore sees it without any
// one-cycle grace. The next JIT return overwrites the slot (one value).
extern "C" void aura_jit_ret_root_set(std::int64_t v) {
    auto* c = roots_ctx();
    c->return_root.store(v, std::memory_order_release);
}
extern "C" void aura_jit_ret_root_clear() {
    auto* c = roots_ctx();
    c->return_root.store(0, std::memory_order_release);
}

extern "C" void aura_pair_roots_push(const std::int64_t* slots, std::uint32_t count) {
    if (!slots || count == 0)
        return;
    auto* c = roots_ctx();
    if (c->depth < kPairRootMax) [[likely]] {
        c->recs[c->depth++] = PairRootRec{slots, count};
        return;
    }
    push_overflow_cold(c, slots, count);
}

extern "C" void aura_pair_roots_pop() {
    auto* c = roots_ctx();
    AURA_HOT_CHECK(c->depth != 0);
    if (c->depth == 0) [[unlikely]]
        return;
    if (c->depth <= kPairRootMax) [[likely]] {
        --c->depth;
        return;
    }
    pop_overflow_cold(c);
}

extern "C" void aura_pair_roots_scan(void (*cb)(std::int64_t, void*), void* ud) {
    if (!cb)
        return;
    auto* c = roots_ctx();
    bool need_conservative = false;
    {
        std::scoped_lock lock(g_pair_roots_reg_mtx);
        scan_ctx_records(*c, cb, ud);
        need_conservative = c->unrecorded_overflow > 0;
    }
    if (need_conservative) [[unlikely]]
        scan_jit_pairs_conservatively(cb, ud);
}

extern "C" void aura_stackmap_roots_scan_cb(void (*callback)(std::int64_t, void*), void* user_data)
    __attribute__((weak));
extern "C" std::uint64_t aura_stackmap_roots_stackmap_depth() noexcept __attribute__((weak));
// Every registered execution context: used by the collector (all parked
// fibers + thread fallbacks) and by the sweep gate.
extern "C" void aura_pair_roots_scan_all(void (*cb)(std::int64_t, void*), void* ud) {
    if (!cb)
        return;
    if (aura_stackmap_roots_scan_cb != nullptr)
        aura_stackmap_roots_scan_cb(cb, ud);
    bool need_conservative = false;
    {
        std::scoped_lock lock(g_pair_roots_reg_mtx);
        for (auto* c : g_pair_roots_registered) {
            scan_ctx_records(*c, cb, ud);
            if (c->unrecorded_overflow > 0)
                need_conservative = true;
        }
    }
    if (need_conservative) [[unlikely]]
        scan_jit_pairs_conservatively(cb, ud);
}

extern "C" std::uint32_t aura_pair_roots_depth() {
    return roots_ctx()->depth;
}

extern "C" std::uint64_t aura_pair_roots_total_depth() {
    std::uint64_t total = 0;
    {
        std::scoped_lock lock(g_pair_roots_reg_mtx);
        for (auto* c : g_pair_roots_registered)
            total += c->depth;
    }
    // Stackmap-backed JIT frames keep their roots in the frame-stack registry
    // instead of PairRootCtx, but still count as rooted native frames for the
    // JIT sweep gate (aura_jit_frames_active == total root depth).
    if (aura_stackmap_roots_stackmap_depth != nullptr)
        total += aura_stackmap_roots_stackmap_depth();
    return total;
}

// Issue #6131: returns 1 only while at least one context is actively in
// unrecorded-overflow conservative fallback (clears automatically on unwind).
extern "C" std::uint32_t aura_pair_roots_overflowed() {
    auto* c = roots_ctx();
    if (c->unrecorded_overflow != 0)
        return 1;
    if (g_pair_roots_unrecorded_total.load(std::memory_order_acquire) == 0)
        return 0;
    std::scoped_lock lock(g_pair_roots_reg_mtx);
    for (auto* r : g_pair_roots_registered) {
        if (r->unrecorded_overflow != 0)
            return 1;
    }
    return 0;
}

extern "C" std::uint32_t aura_pair_roots_active_overflow() {
    auto* c = roots_ctx();
    if (c->depth > kPairRootMax)
        return 1;
    std::scoped_lock lock(g_pair_roots_reg_mtx);
    for (auto* r : g_pair_roots_registered) {
        if (r->depth > kPairRootMax)
            return 1;
    }
    return 0;
}

extern "C" std::uint64_t aura_pair_roots_overflow_total() {
    return g_pair_roots_overflow_total.load(std::memory_order_relaxed);
}

extern "C" std::uint32_t aura_pair_roots_last_overflow_depth() {
    return g_pair_roots_last_overflow_depth.load(std::memory_order_relaxed);
}

extern "C" std::uint32_t aura_pair_roots_max_overflow_depth() {
    return g_pair_roots_max_overflow_depth.load(std::memory_order_relaxed);
}

extern "C" std::uint64_t aura_pair_roots_conservative_fallbacks_total() {
    return g_pair_roots_conservative_fallbacks_total.load(std::memory_order_relaxed);
}

extern "C" std::uint32_t aura_pair_roots_set_force_conservative_for_test(std::uint32_t enable) {
    return g_pair_roots_force_conservative_test.exchange(enable != 0 ? 1u : 0u,
                                                         std::memory_order_acq_rel);
}

extern "C" void aura_set_pair_gc_hook(void (*fn)()) {
    g_pair_gc_hook.store(fn, std::memory_order_release);
}

extern "C" void aura_set_pair_gc_incremental_hook(void (*fn)()) {
    g_pair_gc_inc_hook.store(fn, std::memory_order_release);
}

// Run the evaluator collection from an allocation point. Re-entrant calls are
// ignored; the callback itself is only wired when an Evaluator exists.
extern "C" void aura_maybe_collect_pairs() {
    auto* fn = g_pair_gc_hook.load(std::memory_order_acquire);
    if (!fn)
        return;
    if (std::getenv("AURA_PAIR_GC_TRACE")) {
        std::fprintf(stderr, "[5518] collect seam frames=%llu roots=%llu\n",
                     static_cast<unsigned long long>(aura_jit_frames_active()),
                     static_cast<unsigned long long>(aura_pair_roots_total_depth()));
    }
    std::uint32_t expected = 0;
    if (!g_pair_gc_running.compare_exchange_strong(expected, 1, std::memory_order_acq_rel))
        return;
    fn();
    g_pair_gc_running.store(0, std::memory_order_release);
}

// Drive a bounded incremental GC slice from the amortized JIT pair allocation
// seam (#5739 / #6161) so pair bursts stay within the pacer pause budget while
// synchronous callers (aura_maybe_collect_pairs) keep exact full collection.
extern "C" void aura_maybe_collect_pairs_incremental() {
    auto* fn = g_pair_gc_inc_hook.load(std::memory_order_acquire);
    if (!fn)
        fn = g_pair_gc_hook.load(std::memory_order_acquire);
    if (!fn)
        return;
    if (std::getenv("AURA_PAIR_GC_TRACE")) {
        std::fprintf(stderr, "[5518] collect seam frames=%llu roots=%llu\n",
                     static_cast<unsigned long long>(aura_jit_frames_active()),
                     static_cast<unsigned long long>(aura_pair_roots_total_depth()));
    }
    std::uint32_t expected = 0;
    if (!g_pair_gc_running.compare_exchange_strong(expected, 1, std::memory_order_acq_rel))
        return;
    fn();
    g_pair_gc_running.store(0, std::memory_order_release);
}

extern "C" std::uint32_t aura_pair_gc_armed() {
    static const bool on = [] {
        // Issue #5518: root-mode reclamation is on by default now that the
        // frame roots, per-fiber contexts and the id ranges are in place.
        // AURA_PAIR_GC=0 is the kill switch.
        const char* v = std::getenv("AURA_PAIR_GC");
        return !(v && v[0] == '0');
    }();
    return on && aura_pair_roots_overflowed() == 0 ? 1u : 0u;
}

// ── Issue #5518 phase 2: JIT frame accounting ─────────────────────────
// The sweep may only free JIT pairs when no native frame can still hold one
// in its slot allocas. The JIT emits enter at the body entry and leave in
// every return; an unwind that skips the leave leaks the count upward, which
// keeps the sweep off (safe direction).
static std::atomic<std::uint64_t> g_jit_frames_active{0};
static std::atomic<std::size_t> g_jit_retired_code_count{0};
static std::atomic<AuraJitQuiescentDrainFn> g_jit_quiescent_drain_fn{nullptr};

void aura_jit_register_quiescent_drain(AuraJitQuiescentDrainFn fn) noexcept {
    g_jit_quiescent_drain_fn.store(fn, std::memory_order_release);
}

void aura_jit_note_retired_added(std::size_t count) noexcept {
    if (count != 0)
        g_jit_retired_code_count.fetch_add(count, std::memory_order_release);
}

void aura_jit_note_retired_drained(std::size_t count) noexcept {
    if (count == 0)
        return;
    std::size_t cur = g_jit_retired_code_count.load(std::memory_order_acquire);
    while (cur != 0) {
        const std::size_t next = (cur > count) ? (cur - count) : 0;
        if (g_jit_retired_code_count.compare_exchange_weak(cur, next, std::memory_order_acq_rel,
                                                           std::memory_order_acquire))
            return;
    }
}

// Shard host pins by OS thread so concurrent closure calls do not bounce one
// global cache line. The guard remembers its shard across fiber migration.
struct alignas(128) AuraJitHostPinShard {
    std::atomic<std::uint64_t> pins{0};
};
constexpr std::size_t kAuraJitHostPinShards = 32;
static std::array<AuraJitHostPinShard, kAuraJitHostPinShards> g_jit_host_pin_shards{};
static std::atomic<std::size_t> g_jit_host_pin_next_shard{0};
static thread_local AuraJitHostPinShard* tl_jit_host_pin_shard = nullptr;
static std::atomic<std::uint64_t> g_jit_host_code_pins{0};

static bool aura_jit_host_pins_empty() noexcept {
    if (g_jit_host_code_pins.load(std::memory_order_seq_cst) != 0)
        return false;
    for (const auto& shard : g_jit_host_pin_shards) {
        if (shard.pins.load(std::memory_order_seq_cst) != 0)
            return false;
    }
    return true;
}

bool aura_jit_code_quiescent() noexcept {
    // Dekker pairing with host entry: retirement unpublishes the old code,
    // then checks for readers; a reader publishes its pin, then looks up code.
    std::atomic_thread_fence(std::memory_order_seq_cst);
    return aura_jit_host_pins_empty() && g_jit_frames_active.load(std::memory_order_seq_cst) == 0;
}

void aura_jit_drain_retired_code_if_quiescent() noexcept {
    if (g_jit_retired_code_count.load(std::memory_order_acquire) == 0)
        return;
    if (!aura_jit_code_quiescent())
        return;
    if (const auto drain = g_jit_quiescent_drain_fn.load(std::memory_order_acquire);
        drain != nullptr) {
        drain();
    }
}

void* aura_jit_host_code_pin() noexcept {
    if (tl_jit_host_pin_shard == nullptr) {
        const auto index = g_jit_host_pin_next_shard.fetch_add(1, std::memory_order_relaxed) %
                           kAuraJitHostPinShards;
        tl_jit_host_pin_shard = &g_jit_host_pin_shards.at(index);
    }
    auto* const shard = tl_jit_host_pin_shard;
    shard->pins.fetch_add(1, std::memory_order_seq_cst);
    return shard;
}

void aura_jit_host_code_unpin(void* pin) noexcept {
    auto* shard = static_cast<AuraJitHostPinShard*>(pin);
    const auto previous = shard->pins.fetch_sub(1, std::memory_order_acq_rel);
#if defined(__cpp_contracts)
    contract_assert(previous != 0);
#endif
    if (previous == 1 && g_jit_retired_code_count.load(std::memory_order_acquire) != 0)
        aura_jit_drain_retired_code_if_quiescent();
}

void aura_jit_host_code_enter() noexcept {
    g_jit_host_code_pins.fetch_add(1, std::memory_order_seq_cst);
}

void aura_jit_host_code_leave() noexcept {
    const auto previous = g_jit_host_code_pins.fetch_sub(1, std::memory_order_acq_rel);
#if defined(__cpp_contracts)
    contract_assert(previous != 0);
#endif
    if (previous == 1 && g_jit_retired_code_count.load(std::memory_order_acquire) != 0)
        aura_jit_drain_retired_code_if_quiescent();
}

extern "C" void aura_jit_frame_enter() {
    g_jit_frames_active.fetch_add(1, std::memory_order_seq_cst);
}

extern "C" void aura_jit_frame_leave() {
    // Called by the generated epilogue BEFORE the native return instruction.
    // Never unmap code here: the caller itself may be a retired function.
    // Host guards, later compilation/invalidation, and idle GC perform drains.
    std::uint64_t cur = g_jit_frames_active.load(std::memory_order_relaxed);
    while (cur != 0) {
        if (g_jit_frames_active.compare_exchange_weak(cur, cur - 1, std::memory_order_acq_rel,
                                                      std::memory_order_relaxed))
            return;
    }
}

std::uint64_t aura_jit_frames_active() {
    return g_jit_frames_active.load(std::memory_order_acquire);
}

// ── Issue #5518: pair id recycling ────────────────────────────────────
// An arena scope (tl_arena_push .. tl_arena_pop) mints ids from the fixed
// 2^26 directory. When the scope ends every non-escaping pair it minted is
// dead, so the ids go back on a free batch instead of being burned for the
// life of the process. Hand-off is batched per thread (kFreeBatch) so a
// cons that reuses an id takes no global lock; only a full/empty batch
// touches the pool.
namespace {
std::mutex g_pair_free_mtx;
std::vector<std::uint64_t> g_pair_free_ids;
// Issue #6161: lock-free emptiness check for the cons hot path. Without
// this, every JIT pair allocation took g_pair_free_mtx when no arena scope
// had returned ids yet, serializing all worker threads on one mutex.
std::atomic<std::size_t> g_pair_free_avail{0};
} // namespace

// Segment-direct STW sweep for JIT pair slots: one directory lookup per
// kPairSegSlots (1024), zero CAS per slot (mutators are parked in STW), and
// batched slot/id recycling.
extern "C" std::size_t
aura_pair_sweep_jit_range(std::uint64_t jit_base, std::size_t begin_jx, std::size_t end_jx,
                          const std::uint8_t* marks_data, std::uint64_t owner_tenant,
                          std::uint64_t* highest_live_io,
                          void (*free_slots_fn)(PairSlot* const*, std::size_t)) {
    if (begin_jx >= end_jx || marks_data == nullptr)
        return 0;
    std::uint64_t highest_live = highest_live_io != nullptr ? *highest_live_io : 0;
    std::atomic<PairSegment*>* dir = pair_seg_dir();
    const aura::gc_hooks::JitFinalizeNewbornSliceView newborn_view;
    const bool has_newborn = newborn_view.active();
    const std::size_t span = end_jx - begin_jx;
    std::vector<PairSlot*> all_freed_slots;
    std::vector<std::uint64_t> all_freed_ids;
    all_freed_slots.reserve(span);
    all_freed_ids.reserve(span);
    std::size_t jx = begin_jx;
    while (jx < end_jx) {
        const std::uint64_t id0 = jit_base + static_cast<std::uint64_t>(jx);
        const std::size_t seg_idx = static_cast<std::size_t>(id0 / kPairSegSlots);
        if (seg_idx >= kPairMaxSegs)
            break;
        const std::size_t off0 = static_cast<std::size_t>(id0 % kPairSegSlots);
        const std::size_t seg_rem = std::min(end_jx - jx, kPairSegSlots - off0);
        PairSegment* seg = dir[seg_idx].load(std::memory_order_acquire);
        if (seg == nullptr) {
            jx += seg_rem;
            continue;
        }
        auto* const slots = seg->slots;
        auto* const tenants = seg->tenants;
        for (std::size_t k = 0; k < seg_rem; ++k) {
            const std::size_t cur_jx = jx + k;
            const std::uint64_t id = id0 + static_cast<std::uint64_t>(k);
            if (marks_data[cur_jx] != 0) {
                highest_live = id + 1;
                continue;
            }
            const std::size_t off = off0 + k;
            // Mutators are parked in STW; relaxed slot ops are published by
            // the trailing release fence before STW exits.
            PairSlot* jit_slot = slots[off].load(std::memory_order_relaxed);
            if (jit_slot == nullptr)
                continue;
            if (has_newborn && newborn_view.contains(id)) {
                highest_live = id + 1;
                continue;
            }
            if (tenants[off].load(std::memory_order_relaxed) != owner_tenant) {
                highest_live = id + 1;
                continue;
            }
            slots[off].store(nullptr, std::memory_order_relaxed);
            tenants[off].store(0, std::memory_order_relaxed);
            all_freed_slots.push_back(jit_slot);
            all_freed_ids.push_back(id);
        }
        jx += seg_rem;
    }
    const std::size_t total_freed = all_freed_slots.size();
    if (total_freed > 0) {
        aura::util::thread_fence(std::memory_order_release);
        if (free_slots_fn != nullptr)
            free_slots_fn(all_freed_slots.data(), total_freed);
        std::scoped_lock lock(g_pair_free_mtx);
        g_pair_free_ids.insert(g_pair_free_ids.end(), all_freed_ids.begin(), all_freed_ids.end());
        g_pair_free_avail.store(g_pair_free_ids.size(), std::memory_order_release);
    }
    if (highest_live_io != nullptr)
        *highest_live_io = highest_live;
    return total_freed;
}

// Reverse-order STW sweep for [begin_jx, end_jx): while *highest_live_io == 0
// and no inter-slice newborn tracking is active, freed slots are guaranteed to
// lie in the dead tail above active_jw and need not be pushed to g_pair_free_ids
// (aura_pair_scavenge_jit_prepare reclaims them in O(1) by lowering g_pair_jit_water).
extern "C" std::size_t
aura_pair_sweep_jit_range_rev(std::uint64_t jit_base, std::size_t begin_jx, std::size_t end_jx,
                              const std::uint8_t* marks_data, std::uint64_t owner_tenant,
                              std::uint64_t* highest_live_io,
                              void (*free_slots_fn)(PairSlot* const*, std::size_t)) {
    if (begin_jx >= end_jx || marks_data == nullptr)
        return 0;
    contract_assert(end_jx > begin_jx);
    std::uint64_t highest_live = highest_live_io != nullptr ? *highest_live_io : 0;
    std::atomic<PairSegment*>* dir = pair_seg_dir();
    const aura::gc_hooks::JitFinalizeNewbornSliceView newborn_view;
    const bool has_newborn = newborn_view.active();
    const std::size_t span = end_jx - begin_jx;
    std::vector<PairSlot*> all_freed_slots;
    std::vector<std::uint64_t> all_freed_ids;
    all_freed_slots.reserve(span);
    if (highest_live != 0 || has_newborn)
        all_freed_ids.reserve(span);
    std::size_t rem_end = end_jx;
    while (rem_end > begin_jx) {
        const std::uint64_t last_id = jit_base + static_cast<std::uint64_t>(rem_end - 1);
        const std::size_t seg_idx = static_cast<std::size_t>(last_id / kPairSegSlots);
        const std::size_t off_end = static_cast<std::size_t>(last_id % kPairSegSlots) + 1;
        const std::size_t seg_take = std::min(rem_end - begin_jx, off_end);
        const std::size_t seg_jx_beg = rem_end - seg_take;
        const std::size_t off_beg = off_end - seg_take;
        if (seg_idx >= kPairMaxSegs) {
            rem_end = seg_jx_beg;
            continue;
        }
        PairSegment* seg = dir[seg_idx].load(std::memory_order_acquire);
        if (seg == nullptr) {
            rem_end = seg_jx_beg;
            continue;
        }
        auto* const slots = seg->slots;
        auto* const tenants = seg->tenants;
        const std::uint64_t id_beg = jit_base + static_cast<std::uint64_t>(seg_jx_beg);
        for (std::size_t k = seg_take; k-- > 0;) {
            const std::size_t cur_jx = seg_jx_beg + k;
            const std::uint64_t id = id_beg + static_cast<std::uint64_t>(k);
            if (marks_data[cur_jx] != 0) {
                if (id + 1 > highest_live)
                    highest_live = id + 1;
                continue;
            }
            const std::size_t off = off_beg + k;
            PairSlot* jit_slot = slots[off].load(std::memory_order_relaxed);
            if (jit_slot == nullptr)
                continue;
            if (has_newborn && newborn_view.contains(id)) {
                if (id + 1 > highest_live)
                    highest_live = id + 1;
                continue;
            }
            if (tenants[off].load(std::memory_order_relaxed) != owner_tenant) {
                if (id + 1 > highest_live)
                    highest_live = id + 1;
                continue;
            }
            slots[off].store(nullptr, std::memory_order_relaxed);
            tenants[off].store(0, std::memory_order_relaxed);
            all_freed_slots.push_back(jit_slot);
            if (highest_live != 0 || has_newborn)
                all_freed_ids.push_back(id);
        }
        rem_end = seg_jx_beg;
    }
    const std::size_t total_freed = all_freed_slots.size();
    if (total_freed > 0) {
        aura::util::thread_fence(std::memory_order_release);
        if (free_slots_fn != nullptr)
            free_slots_fn(all_freed_slots.data(), total_freed);
        if (!all_freed_ids.empty()) {
            std::scoped_lock lock(g_pair_free_mtx);
            g_pair_free_ids.insert(g_pair_free_ids.end(), all_freed_ids.begin(),
                                   all_freed_ids.end());
            g_pair_free_avail.store(g_pair_free_ids.size(), std::memory_order_release);
        }
    }
    if (highest_live_io != nullptr)
        *highest_live_io = highest_live;
    return total_freed;
}

extern "C" void aura_pair_id_recycle(std::uint64_t id) {
    TLarena& a = g_tl_arena;
    if (a.free_n >= TLarena::kFreeBatch) {
        std::scoped_lock lock(g_pair_free_mtx);
        g_pair_free_ids.insert(g_pair_free_ids.end(), a.free_ids, a.free_ids + a.free_n);
        g_pair_free_avail.store(g_pair_free_ids.size(), std::memory_order_release);
        a.free_n = 0;
    }
    a.free_ids[a.free_n++] = id;
}

std::uint64_t aura_pair_id_take_recycled() {
    TLarena& a = g_tl_arena;
    if (a.free_n == 0) {
        if (g_pair_free_avail.load(std::memory_order_acquire) == 0)
            return kNoRecycledPairId;
        std::scoped_lock lock(g_pair_free_mtx);
        const std::size_t n = std::min<std::size_t>(TLarena::kFreeBatch, g_pair_free_ids.size());
        if (n == 0) {
            g_pair_free_avail.store(0, std::memory_order_release);
            return kNoRecycledPairId;
        }
        std::copy(g_pair_free_ids.end() - static_cast<std::ptrdiff_t>(n), g_pair_free_ids.end(),
                  a.free_ids);
        g_pair_free_ids.resize(g_pair_free_ids.size() - n);
        g_pair_free_avail.store(g_pair_free_ids.size(), std::memory_order_release);
        a.free_n = static_cast<std::uint32_t>(n);
    }
    return a.free_ids[--a.free_n];
}

// Walk this thread's arena-pair recs back to the saved watermark, release
// each id and stop there. Called from tl_arena_pop / reset / destroy while
// the rec memory is still inside the arena (before the offset rewind).
extern "C" void aura_pair_scope_release_to(TLarena* arena, TLarena::PairIdRec* stop) {
    if (!arena)
        return;
    while (arena->pair_rec_head != stop) {
        auto* rec = arena->pair_rec_head;
        if (!rec)
            break; // defensive: watermark from another thread / lost chain
        g_pair_slots.release(static_cast<std::size_t>(rec->id), rec->slot);
        aura_pair_id_recycle(rec->id);
        arena->pair_rec_head = rec->prev;
    }
    arena->pair_rec_head = stop;
}

// Record a scoped arena pair. No-op outside a scope: an unscoped arena cons
// has no known death point, so its id keeps the old (leak-until-exit)
// contract.
extern "C" void aura_note_arena_pair(std::int64_t id, PairSlot* slot) {
    if (id < 0 || !slot)
        return;
    TLarena& a = g_tl_arena;
    if (a.mark_depth == 0)
        return;
    auto* rec = static_cast<TLarena::PairIdRec*>(
        tl_arena_alloc(&a, sizeof(TLarena::PairIdRec), alignof(TLarena::PairIdRec)));
    if (!rec)
        return;
    rec->id = static_cast<std::uint64_t>(id);
    rec->slot = slot;
    rec->prev = a.pair_rec_head;
    a.pair_rec_head = rec;
}

std::int64_t PairSlotTable::push_back(PairSlot* slot) {
    const auto limit = pair_id_limit();
    for (;;) {
        // Issue #5518: a scoped pop returned ids to this thread's free
        // batch; reuse one before claiming fresh directory space. The
        // placeholder push_back(nullptr) path (IR MakePair grow) must not
        // consume recycled ids: it only advances size() for its own index.
        if (slot != nullptr) {
            const std::uint64_t rid = aura_pair_id_take_recycled();
            if (rid != kNoRecycledPairId) {
                PairSegment* rseg = pair_segment(static_cast<std::size_t>(rid), /*create=*/true);
                if (rseg) {
                    const std::size_t roff = static_cast<std::size_t>(rid) % kPairSegSlots;
                    rseg->tenants[roff].store(0, std::memory_order_release);
                    PairSlot* rexpected = nullptr;
                    if (rseg->slots[roff].compare_exchange_strong(rexpected, slot,
                                                                  std::memory_order_release,
                                                                  std::memory_order_acquire)) {
                        aura::gc_hooks::note_jit_pair_published(rid);
                        return static_cast<std::int64_t>(rid);
                    }
                }
                continue; // cell taken by a concurrent publisher; take another
            }
        }
        const std::uint64_t ep = g_pair_claim_epoch.load(std::memory_order_acquire);
        std::uint64_t id = 0;
        if (slot != nullptr) {
            // JIT range: a separate cursor, so the evaluator's pairs_ indexes
            // and JIT ids never share an index (#5631).
            if (tls_jit_pair_ids.epoch != ep) {
                tls_jit_pair_ids.next = 0;
                tls_jit_pair_ids.end = 0;
                tls_jit_pair_ids.epoch = ep;
            }
            if (tls_jit_pair_ids.next >= tls_jit_pair_ids.end) {
                const std::uint64_t base =
                    g_pair_jit_water.fetch_add(kPairIdBatch, std::memory_order_acq_rel);
                if (base >= limit) {
                    note_pair_capacity_exhausted();
                    return -1;
                }
                tls_jit_pair_ids.next = base;
                tls_jit_pair_ids.end = (base + kPairIdBatch > limit) ? limit : base + kPairIdBatch;
                tls_jit_pair_ids.epoch = ep;
            }
            id = tls_jit_pair_ids.next++;
            if (id >= limit) {
                note_pair_capacity_exhausted();
                return -1;
            }
        } else {
            if (tls_pair_ids.epoch != ep) {
                tls_pair_ids.next = 0;
                tls_pair_ids.end = 0;
                tls_pair_ids.epoch = ep;
            }
            if (tls_pair_ids.next >= tls_pair_ids.end) {
                const std::uint64_t hw = high_water_.load(std::memory_order_relaxed);
                if (hw >= limit || hw >= pair_jit_base()) {
                    note_pair_capacity_exhausted();
                    return -1;
                }
                const std::uint64_t base =
                    high_water_.fetch_add(kPairIdBatch, std::memory_order_acq_rel);
                if (base >= limit || base >= pair_jit_base()) {
                    note_pair_capacity_exhausted();
                    return -1;
                }
                std::uint64_t end = base + kPairIdBatch;
                if (end > limit)
                    end = limit;
                if (end > pair_jit_base())
                    end = pair_jit_base();
                tls_pair_ids.next = base;
                tls_pair_ids.end = end;
                tls_pair_ids.epoch = ep;
            }
            id = tls_pair_ids.next++;
            if (id >= limit || id >= pair_jit_base())
                return -1;
        }
        PairSegment* seg = pair_segment(static_cast<std::size_t>(id), /*create=*/true);
        if (!seg)
            return -1;
        const std::size_t off = static_cast<std::size_t>(id) % kPairSegSlots;
        // Interpreter MakePair calls push_back(nullptr) only to advance
        // size() past its pairs_ index. Leave the cell empty so store()
        // can install there; do not publish a null pointer.
        if (slot == nullptr)
            return static_cast<std::int64_t>(id);
        // Drop a stale stamp before the pointer is visible (#4057 reset).
        // A lost CAS (mirror installed this hole) must not be retried with
        // a plain store — that would clobber the mirror. The next id in
        // this thread's run is still ours.
        seg->tenants[off].store(0, std::memory_order_release);
        PairSlot* expected = nullptr;
        if (seg->slots[off].compare_exchange_strong(expected, slot, std::memory_order_release,
                                                    std::memory_order_acquire)) {
            if (slot != nullptr && id >= pair_jit_base())
                aura::gc_hooks::note_jit_pair_published(id);
            return static_cast<std::int64_t>(id);
        }
    }
}

bool PairSlotTable::release(std::size_t id, PairSlot* expect) {
    const std::uint64_t jw = g_pair_jit_water.load(std::memory_order_acquire);
    if (id >= pair_jit_base() && id >= jw)
        return false;
    PairSegment* seg = pair_segment(id, /*create=*/false);
    if (!seg)
        return false;
    const std::size_t off = id % kPairSegSlots;
    PairSlot* expected = expect;
    const bool cleared = seg->slots[off].compare_exchange_strong(
        expected, nullptr, std::memory_order_release, std::memory_order_acquire);
    if (cleared)
        seg->tenants[off].store(0, std::memory_order_release);
    return cleared;
}

void PairSlotTable::store(std::size_t id, PairSlot* slot) {
    PairSegment* seg = pair_segment(id, /*create=*/true);
    if (!seg)
        return;
    // Install only into an empty cell. A hot-path publisher may already
    // own this index; a plain store would overwrite that pair.
    auto& cell = seg->slots[id % kPairSegSlots];
    PairSlot* expected = nullptr;
    if (cell.compare_exchange_strong(expected, slot, std::memory_order_release,
                                     std::memory_order_acquire) &&
        slot != nullptr && id >= pair_jit_base())
        aura::gc_hooks::note_jit_pair_published(id);
}

void PairSlotTable::clear() {
    const std::uint64_t n = high_water_.exchange(0, std::memory_order_acq_rel);
    const std::uint64_t jw = g_pair_jit_water.exchange(pair_jit_base(), std::memory_order_acq_rel);
    g_pair_claim_epoch.fetch_add(1, std::memory_order_release);
    // Quiescent reset (aura_reset_runtime). Zero the cells the next claim
    // will reuse so publish can CAS from nullptr, and drop any stamp that
    // would otherwise reattach to the recycled index (#4057).
    if (n == 0 && jw <= pair_jit_base())
        return;
    const auto limit = static_cast<std::uint64_t>(kPairMaxSegs) * kPairSegSlots;
    const std::uint64_t upto = n < limit ? n : limit;
    const std::uint64_t segs = (upto + kPairSegSlots - 1) / kPairSegSlots;
    std::atomic<PairSegment*>* dir = pair_seg_dir();
    for (std::uint64_t s = 0; s < segs; ++s) {
        PairSegment* seg = dir[s].load(std::memory_order_acquire);
        if (!seg)
            continue;
        const std::uint64_t begin = s * kPairSegSlots;
        const std::uint64_t end = (begin + kPairSegSlots < upto) ? begin + kPairSegSlots : upto;
        for (std::uint64_t id = begin; id < end; ++id) {
            const std::size_t off = static_cast<std::size_t>(id - begin);
            seg->slots[off].store(nullptr, std::memory_order_relaxed);
            seg->tenants[off].store(0, std::memory_order_relaxed);
        }
    }
    // Issue #5631: the JIT range reset too, so a recycled process cannot see
    // a stale published cell above the base.
    if (jw > pair_jit_base()) {
        const std::uint64_t jsegs = (jw - pair_jit_base() + kPairSegSlots - 1) / kPairSegSlots;
        for (std::uint64_t s = 0; s < jsegs; ++s) {
            const std::uint64_t begin = pair_jit_base() + s * kPairSegSlots;
            PairSegment* seg = dir[begin / kPairSegSlots].load(std::memory_order_acquire);
            if (!seg)
                continue;
            const std::uint64_t end = std::min<std::uint64_t>(begin + kPairSegSlots, jw);
            for (std::uint64_t id = begin; id < end; ++id) {
                const std::size_t off = static_cast<std::size_t>(id % kPairSegSlots);
                seg->slots[off].store(nullptr, std::memory_order_relaxed);
                seg->tenants[off].store(0, std::memory_order_relaxed);
            }
        }
    }
}

void PairSlotTable::stamp_tenant(std::size_t id, std::uint64_t tenant) {
    PairSegment* seg = pair_segment(id, /*create=*/true);
    if (!seg)
        return;
    seg->tenants[id % kPairSegSlots].store(tenant, std::memory_order_release);
}

std::uint64_t PairSlotTable::load_tenant(std::size_t id) const {
    const std::uint64_t jw = g_pair_jit_water.load(std::memory_order_acquire);
    if (id >= pair_jit_base() && id >= jw)
        return 0;
    PairSegment* seg = pair_segment(id, /*create=*/false);
    if (!seg)
        return 0;
    return seg->tenants[id % kPairSegSlots].load(std::memory_order_acquire);
}

PairTenantTable::Ref PairTenantTable::operator[](std::size_t id) {
    const std::uint64_t snap =
        (id < size_.load(std::memory_order_acquire)) ? g_pair_slots.load_tenant(id) : 0;
    return Ref(this, id, snap);
}

std::size_t PairTenantTable::size() const {
    return static_cast<std::size_t>(size_.load(std::memory_order_acquire));
}

void PairTenantTable::push_back(std::uint64_t tenant) {
    const std::size_t id = static_cast<std::size_t>(size_.fetch_add(1, std::memory_order_acq_rel));
    g_pair_slots.stamp_tenant(id, tenant);
}

void PairTenantTable::resize(std::size_t n, std::uint64_t /*fill*/) {
    // Grow-only. Cells already read as 0 until stamped. A shrink would
    // hide a stamp another cons just published.
    std::uint64_t cur = size_.load(std::memory_order_relaxed);
    while (cur < n &&
           !size_.compare_exchange_weak(cur, static_cast<std::uint64_t>(n),
                                        std::memory_order_release, std::memory_order_relaxed)) {
    }
}

void PairTenantTable::clear() {
    size_.store(0, std::memory_order_release);
}

PairTenantTable::Ref& PairTenantTable::Ref::operator=(std::uint64_t tenant) {
    g_pair_slots.stamp_tenant(id_, tenant);
    // Issue #6161: the logical table must cover this index, but a per-pair
    // CAS on the shared size_ word serialized JIT cons workers. Grow once per
    // segment-sized id run instead; reads still see already-stamped slots.
    const auto need = static_cast<std::uint64_t>(id_) + 1;
    if (table_->size_.load(std::memory_order_relaxed) < need) {
        const auto batch = static_cast<std::uint64_t>(kPairSegSlots);
        const std::uint64_t boundary = ((need + batch - 1) / batch) * batch;
        table_->resize(static_cast<std::size_t>(boundary), 0);
    }
    snap_ = tenant;
    return *this;
}

extern "C" PairSlot* aura_pair_tls_bump() {
    if (!tls_pair_bump.slab || tls_pair_bump.used >= kPairSlabCap) {
        PairSlab* raw_slab = nullptr;
#if defined(__unix__) || defined(__APPLE__)
        void* mapped = ::mmap(nullptr, sizeof(PairSlab), PROT_READ | PROT_WRITE,
                              MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mapped == MAP_FAILED)
            return nullptr;
        raw_slab = static_cast<PairSlab*>(mapped);
        raw_slab->magic = kPairSlabMagic;
        raw_slab->cap = kPairSlabCap;
        raw_slab->free_count = 0;
#else
        raw_slab = new (std::nothrow) PairSlab();
        if (raw_slab == nullptr)
            return nullptr;
#endif
        PairSlabPtr fresh(raw_slab);
        PairSlab* slab = fresh.get();
        {
            std::scoped_lock<std::mutex> lock(g_pair_slabs_mtx);
            g_pair_slabs.push_back(std::move(fresh));
        }
        g_pair_slab_publishes.fetch_add(1, std::memory_order_relaxed);
        tls_pair_bump.slab = slab;
        tls_pair_bump.used = 0;
    }
    return &tls_pair_bump.slab->slots[tls_pair_bump.used++];
}

extern "C" std::size_t aura_pair_slab_scavenge_slots(PairSlot** slots, std::size_t count) {
    if (slots == nullptr || count < kPairSlabCap)
        return count;
    std::scoped_lock<std::mutex> lock(g_pair_slabs_mtx);
    if (g_pair_slabs.empty())
        return count;
    // PairSlab is mmap'd and alignas(4 KiB), sizeof 16 KiB, and carries a
    // magic header. The owning slab is therefore one of the at most four
    // page bases at or below the slot, which avoids sorting every slab and
    // binary-searching it once per pooled slot.
    for (const auto& slab : g_pair_slabs)
        slab->free_count = 0;
    const auto find_slab = [](const PairSlot* p) noexcept -> PairSlab* {
        const auto addr = reinterpret_cast<std::uintptr_t>(p);
        const auto page = addr & ~static_cast<std::uintptr_t>(::aura::scale::kFourK - 1);
        for (std::uintptr_t k = 0; k < kPairSlabBytes / ::aura::scale::kFourK; ++k) {
            if (page < k * ::aura::scale::kFourK)
                break;
            auto* cand = reinterpret_cast<PairSlab*>(page - k * ::aura::scale::kFourK);
            if (cand->magic != kPairSlabMagic || cand->cap != kPairSlabCap)
                continue;
            const auto base = reinterpret_cast<std::uintptr_t>(cand);
            const auto slots_begin = base + offsetof(PairSlab, slots);
            if (addr >= slots_begin && addr < base + sizeof(PairSlab))
                return cand;
        }
        return nullptr;
    };
    for (std::size_t i = 0; i < count; ++i) {
        if (PairSlot* p = slots[i]) {
            if (PairSlab* slab = find_slab(p))
                ++slab->free_count;
        }
    }
    bool any_empty = false;
    for (const auto& slab_ptr : g_pair_slabs) {
        const PairSlab* slab = slab_ptr.get();
        if (slab->free_count == kPairSlabCap) {
            any_empty = true;
            break;
        }
    }
    std::size_t kept = count;
    if (any_empty) {
        kept = 0;
        for (std::size_t i = 0; i < count; ++i) {
            PairSlot* p = slots[i];
            if (p == nullptr)
                continue;
            const PairSlab* slab = find_slab(p);
            if (slab != nullptr && slab->free_count == kPairSlabCap)
                continue;
            slots[kept++] = p;
        }
    }
    // Issue #6318: order remaining free slots so higher free_count (sparser)
    // slabs sit at the front and fuller slabs sit at the back (popped first),
    // allowing sparse slabs to drain to 100% empty and unmap on the next cycle.
    if (kept > 1 && g_pair_slabs.size() > 1) {
        std::sort(slots, slots + kept, [&find_slab](const PairSlot* a, const PairSlot* b) noexcept {
            const PairSlab* sa = a ? find_slab(a) : nullptr;
            const PairSlab* sb = b ? find_slab(b) : nullptr;
            const std::uint32_t fa = sa ? sa->free_count : 0u;
            const std::uint32_t fb = sb ? sb->free_count : 0u;
            return fa > fb;
        });
    }
    if (!any_empty)
        return kept;
    if (tls_pair_bump.slab != nullptr && tls_pair_bump.used >= kPairSlabCap) {
        tls_pair_bump.slab = nullptr;
        tls_pair_bump.used = 0;
    }
    std::erase_if(g_pair_slabs,
                  [](const PairSlabPtr& s) noexcept { return s->free_count == kPairSlabCap; });
    if (g_pair_slabs.capacity() >
        std::max<std::size_t>(::aura::scale::kTwoHundredFiftySix, g_pair_slabs.size() * 2))
        g_pair_slabs.shrink_to_fit();
    return kept;
}

extern "C" std::uint64_t aura_pair_scavenge_jit_prepare(std::uint64_t highest_live_jit_id) {
    const std::uint64_t jit_base = pair_jit_base();
    const std::uint64_t old_jw = g_pair_jit_water.load(std::memory_order_acquire);
    if (old_jw <= jit_base)
        return old_jw;

    // Flush current thread's recycled JIT pair IDs into the shared free pool
    // before trimming dead tail IDs.
    TLarena& a = g_tl_arena;
    if (a.free_n > 0) {
        std::scoped_lock<std::mutex> lock(g_pair_free_mtx);
        g_pair_free_ids.insert(g_pair_free_ids.end(), a.free_ids, a.free_ids + a.free_n);
        g_pair_free_avail.store(g_pair_free_ids.size(), std::memory_order_release);
        a.free_n = 0;
    }

    std::uint64_t target_jw = jit_base;
    if (highest_live_jit_id > jit_base) {
        const std::uint64_t span = highest_live_jit_id - jit_base;
        const std::uint64_t batches = (span + kPairIdBatch - 1) / kPairIdBatch;
        target_jw = jit_base + batches * kPairIdBatch;
    }
    std::uint64_t active_jw = old_jw;
    if (target_jw < old_jw) {
        std::uint64_t expected = old_jw;
        if (g_pair_jit_water.compare_exchange_strong(expected, target_jw, std::memory_order_acq_rel,
                                                     std::memory_order_acquire)) {
            g_pair_claim_epoch.fetch_add(1, std::memory_order_release);
            active_jw = target_jw;
        } else {
            active_jw = expected;
        }
    }

    {
        std::scoped_lock<std::mutex> lock(g_pair_free_mtx);
        if (active_jw < old_jw && !g_pair_free_ids.empty()) {
            std::erase_if(g_pair_free_ids,
                          [active_jw](std::uint64_t id) noexcept { return id >= active_jw; });
        }
        if (g_pair_free_ids.capacity() >
            std::max<std::size_t>(::aura::scale::kSixtyFourK, g_pair_free_ids.size() * 2))
            g_pair_free_ids.shrink_to_fit();
        g_pair_free_avail.store(g_pair_free_ids.size(), std::memory_order_release);
    }
    // Physical pages of empty PairSegments (including dead tail segments above
    // active_jw) are returned incrementally by aura_pair_scavenge_jit_segment(s)
    // across [jit_base/kPairSegSlots, (old_jw+kPairSegSlots-1)/kPairSegSlots).
    return old_jw;
}

extern "C" void aura_pair_scavenge_jit_segments(std::uint64_t highest_live_jit_id) {
    const std::uint64_t jit_base = pair_jit_base();
    const std::uint64_t old_jw = aura_pair_scavenge_jit_prepare(highest_live_jit_id);
    if (old_jw <= jit_base)
        return;
    const std::size_t seg_begin = static_cast<std::size_t>(jit_base / kPairSegSlots);
    const std::size_t seg_end =
        static_cast<std::size_t>((old_jw + kPairSegSlots - 1) / kPairSegSlots);
    for (std::size_t s = seg_begin; s < seg_end && s < kPairMaxSegs; ++s)
        aura_pair_scavenge_jit_segment(s);
}

// One segment of the empty-JIT-segment scan, so full-cycle finalize can
// spread the scan and its page returns across STW slices.
extern "C" void aura_pair_scavenge_jit_segment(std::size_t s) {
    if (s >= kPairMaxSegs)
        return;
    // Return OS pages of completely empty JIT PairSegments (zero-on-fault
    // preserves the exact nullptr/0 empty segment state without unlinking).
    std::atomic<PairSegment*>* dir = pair_seg_dir();
    {
        PairSegment* seg = dir[s].load(std::memory_order_acquire);
        if (seg == nullptr)
            return;
        bool empty = true;
        for (std::size_t off = 0; off < kPairSegSlots; ++off) {
            if (seg->slots[off].load(std::memory_order_relaxed) != nullptr) {
                empty = false;
                break;
            }
        }
        if (empty)
            (void)aura::region_heap::platform::return_pages_thp_safe(seg, sizeof(PairSegment));
    }
}

extern "C" void aura_pair_jit_segment_range(std::uint64_t old_jw, std::size_t* begin,
                                            std::size_t* end) {
    const std::uint64_t jit_base = pair_jit_base();
    *begin = static_cast<std::size_t>(jit_base / kPairSegSlots);
    *end = static_cast<std::size_t>((old_jw + kPairSegSlots - 1) / kPairSegSlots);
    if (old_jw <= jit_base)
        *end = *begin;
}

extern "C" std::uint64_t aura_pair_jit_water_now() {
    return g_pair_jit_water.load(std::memory_order_acquire);
}

extern "C" std::uint64_t aura_pair_slab_publish_count() {
    return g_pair_slab_publishes.load(std::memory_order_relaxed);
}

namespace {
void free_pair_slabs() {
    std::scoped_lock<std::mutex> lock(g_pair_slabs_mtx);
    g_pair_slabs.clear();
}
} // namespace

// Arena allocation flag (CLI --no-arena / runtime bridges).
bool g_use_arena = true;

// Flat hash table index space (Phase 4c / Issue #6065 paged store).
namespace {
constexpr std::size_t kHashChunkBits = 10; // 1024 slots / chunk
constexpr std::size_t kHashChunkSize = std::size_t{1} << kHashChunkBits;
constexpr std::size_t kHashChunkMask = kHashChunkSize - 1;
constexpr std::size_t kHashMaxChunks = std::size_t{1} << 16U; // 64M tables

struct HashDirSlot {
    FlatHashTable* table{nullptr};
    std::atomic<std::uint8_t> reachable{1};
    std::atomic<std::uint8_t> layout_flags{0};
};

struct HashDirChunk {
    std::array<HashDirSlot, kHashChunkSize> slots{};
};

std::array<std::atomic<HashDirChunk*>, kHashMaxChunks> g_hash_dir_chunks{};

HashDirChunk* hash_dir_ensure_chunk(std::size_t chunk_idx) {
    if (chunk_idx >= kHashMaxChunks)
        return nullptr;
    if (auto* existing = g_hash_dir_chunks.at(chunk_idx).load(std::memory_order_acquire))
        return existing;
    auto fresh = std::make_unique<HashDirChunk>();
    HashDirChunk* expected = nullptr;
    if (g_hash_dir_chunks.at(chunk_idx).compare_exchange_strong(
            expected, fresh.get(), std::memory_order_acq_rel, std::memory_order_acquire)) {
        return fresh.release();
    }
    return expected;
}

HashDirSlot* hash_dir_slot_mut(std::size_t idx) noexcept {
    const std::size_t chunk_idx = idx >> kHashChunkBits;
    if (chunk_idx >= kHashMaxChunks)
        return nullptr;
    auto* chunk = g_hash_dir_chunks.at(chunk_idx).load(std::memory_order_acquire);
    return chunk != nullptr ? &chunk->slots.at(idx & kHashChunkMask) : nullptr;
}

const HashDirSlot* hash_dir_slot_const(std::size_t idx) noexcept {
    return hash_dir_slot_mut(idx);
}
} // namespace

FlatHashTable* HashTableStore::load(std::size_t idx) const noexcept {
    const auto* slot_ptr = hash_dir_slot_const(idx);
    if (slot_ptr == nullptr)
        return nullptr;
    return std::atomic_ref<FlatHashTable*>(const_cast<FlatHashTable*&>(slot_ptr->table))
        .load(std::memory_order_acquire);
}

void HashTableStore::store(std::size_t idx, FlatHashTable* ptr) noexcept {
    if (auto* slot_ptr = hash_dir_slot_mut(idx))
        std::atomic_ref<FlatHashTable*>(slot_ptr->table).store(ptr, std::memory_order_release);
}

FlatHashTable*& HashTableStore::operator[](std::size_t idx) noexcept {
    return hash_dir_slot_mut(idx)->table;
}

void HashTableStore::push_back(FlatHashTable* ptr) {
    const std::size_t idx = size_.load(std::memory_order_relaxed);
    const std::size_t chunk_idx = idx >> kHashChunkBits;
    auto* chunk = hash_dir_ensure_chunk(chunk_idx);
    if (chunk == nullptr)
        return;
    auto& slot = chunk->slots.at(idx & kHashChunkMask);
    slot.reachable.store(1, std::memory_order_relaxed);
    slot.layout_flags.store(kHashLayoutMixed, std::memory_order_relaxed);
    std::atomic_ref<FlatHashTable*>(slot.table).store(ptr, std::memory_order_release);
    size_.store(idx + 1, std::memory_order_release);
}

void HashTableStore::clear() noexcept {
    const std::size_t old_n = size_.exchange(0, std::memory_order_acq_rel);
    for (std::size_t idx = 0; idx < old_n; ++idx) {
        if (auto* slot = hash_dir_slot_mut(idx)) {
            std::atomic_ref<FlatHashTable*>(slot->table).store(nullptr, std::memory_order_relaxed);
            slot->reachable.store(1, std::memory_order_relaxed);
            slot->layout_flags.store(kHashLayoutMixed, std::memory_order_relaxed);
        }
    }
}

void HashTableStore::set_reachable(std::size_t idx, std::uint8_t val) noexcept {
    if (auto* slot = hash_dir_slot_mut(idx))
        slot->reachable.store(val, std::memory_order_release);
}

std::uint8_t HashTableStore::get_reachable(std::size_t idx) const noexcept {
    const auto* slot = hash_dir_slot_const(idx);
    return slot != nullptr ? slot->reachable.load(std::memory_order_acquire) : 1;
}

void HashTableStore::set_layout_flags(std::size_t idx, std::uint8_t flags) noexcept {
    if (auto* slot = hash_dir_slot_mut(idx))
        slot->layout_flags.store(flags, std::memory_order_release);
}

std::uint8_t HashTableStore::get_layout_flags(std::size_t idx) const noexcept {
    const auto* slot = hash_dir_slot_const(idx);
    return slot != nullptr ? slot->layout_flags.load(std::memory_order_acquire) : kHashLayoutMixed;
}

void HashTableStore::note_kv_layout(std::size_t idx, std::int64_t key_raw,
                                    std::int64_t val_raw) noexcept {
    auto* slot = hash_dir_slot_mut(idx);
    if (slot == nullptr)
        return;
    std::uint8_t cur = slot->layout_flags.load(std::memory_order_relaxed);
    if (cur == kHashLayoutMixed)
        return;
    const bool key_imm = gc_raw_is_no_pointer_imm(key_raw);
    const bool val_imm = gc_raw_is_no_pointer_imm(val_raw);
    for (;;) {
        auto next = static_cast<unsigned>(cur);
        if ((next & static_cast<unsigned>(kHashLayoutKeysNoPtr)) != 0U && !key_imm)
            next &= ~static_cast<unsigned>(kHashLayoutKeysNoPtr);
        if ((next & static_cast<unsigned>(kHashLayoutValsNoPtr)) != 0U && !val_imm)
            next &= ~static_cast<unsigned>(kHashLayoutValsNoPtr);
        const auto next_u8 = static_cast<std::uint8_t>(next);
        if (next_u8 == cur)
            return;
        if (slot->layout_flags.compare_exchange_weak(cur, next_u8, std::memory_order_acq_rel,
                                                     std::memory_order_relaxed)) {
            return;
        }
    }
}

HashTableStore g_hash_tables;

void aura_hash_set_layout_flags(std::size_t hidx, std::uint8_t flags) noexcept {
    g_hash_tables.set_layout_flags(hidx, flags);
}

void aura_hash_note_kv_layout(std::size_t hidx, std::int64_t key_raw,
                              std::int64_t val_raw) noexcept {
    g_hash_tables.note_kv_layout(hidx, key_raw, val_raw);
}
// Issue #4093: owner-principal stamps parallel to g_hash_tables (see
// runtime_shared.h) — stamped at every g_hash_tables.push_back alloc site
// from aura_jit_owner_capability_tenant(), the same #4057 pair-slot shape.
std::vector<std::uint64_t> g_hash_tenants;

// Issue #4110: the stamp every g_hash_tables.push_back site owes the
// parallel array above — one SSOT helper instead of a copy next to each of
// the ~100 evaluator mint sites (query results, observability, persist,
// compile hashes...). Same body as the #4093 vector-constructor stamp:
// resize-to-size first, then stamp the back slot from the owner hook.
// Callers invoke this immediately after their push_back; the back slot IS
// the pushed table (no intervening push).
void aura_hash_stamp_new_table_owner() {
    const std::scoped_lock registry_lock(aura_hash_registry_mutex());
    if (g_hash_tenants.size() < g_hash_tables.size())
        g_hash_tenants.resize(g_hash_tables.size(), 0);
    g_hash_tenants[g_hash_tables.size() - 1] = aura_jit_owner_capability_tenant();
}

// Issue #5190. Default 1 so a table this vector has not classified is
// treated as published (hash-set! still needs Mutate). mint / hash-copy /
// the JIT allocator clear the slot they just published.
namespace {
std::vector<std::uint8_t> g_hash_workspace_reachable;

void ensure_hash_reachable_size(std::uint64_t hidx) {
    if (g_hash_workspace_reachable.size() <= hidx)
        g_hash_workspace_reachable.resize(static_cast<std::size_t>(hidx) + 1, 1);
}
} // namespace

extern "C" void aura_hash_mark_local(std::uint64_t hidx) {
    g_hash_tables.set_reachable(static_cast<std::size_t>(hidx), 0);
}

extern "C" void aura_hash_mark_workspace_reachable(std::uint64_t hidx) {
    g_hash_tables.set_reachable(static_cast<std::size_t>(hidx), 1);
}

extern "C" int aura_hash_is_workspace_reachable(std::uint64_t hidx) {
    return g_hash_tables.get_reachable(static_cast<std::size_t>(hidx)) != 0 ? 1 : 0;
}

namespace {
thread_local std::int64_t t_hash_mutate_stack[8];
thread_local int t_hash_mutate_depth = 0;
} // namespace

extern "C" void aura_hash_mutate_operand_push(std::int64_t hash_val) {
    if (t_hash_mutate_depth < 8)
        t_hash_mutate_stack[t_hash_mutate_depth] = hash_val;
    ++t_hash_mutate_depth;
}

extern "C" void aura_hash_mutate_operand_pop() {
    if (t_hash_mutate_depth > 0)
        --t_hash_mutate_depth;
}

extern "C" int aura_hash_mutate_operand_is_unpublished() {
    if (t_hash_mutate_depth <= 0 || t_hash_mutate_depth > 8)
        return 0;
    const auto hash_val = t_hash_mutate_stack[t_hash_mutate_depth - 1];
    const auto hidx = static_cast<std::uint64_t>(hash_val) >> 6;
    return aura_hash_is_workspace_reachable(hidx) == 0 ? 1 : 0;
}

// Issue #5195: the vector-set! / vector-fill! side of the same channel.
// The caller already classified the target against its own reachability
// table, so this stack carries the yes/no bit; there is no second table to
// keep in sync. No pushed target keeps the Mutate choke (fail closed).
namespace {
// std::array (not a built-in array) keeps the push/pop off the
// cppcoreguidelines-pro-bounds-constant-array-index baseline.
thread_local std::array<std::uint8_t, 8> t_vector_mutate_stack{};
thread_local int t_vector_mutate_depth = 0;
} // namespace

extern "C" void aura_vector_mutate_operand_push(int unpublished) {
    if (t_vector_mutate_depth < static_cast<int>(t_vector_mutate_stack.size()))
        t_vector_mutate_stack.at(static_cast<std::size_t>(t_vector_mutate_depth)) =
            unpublished != 0 ? 1 : 0;
    ++t_vector_mutate_depth;
}

extern "C" void aura_vector_mutate_operand_pop() {
    if (t_vector_mutate_depth > 0)
        --t_vector_mutate_depth;
}

extern "C" int aura_vector_mutate_operand_is_unpublished() {
    if (t_vector_mutate_depth <= 0 ||
        t_vector_mutate_depth > static_cast<int>(t_vector_mutate_stack.size()))
        return 0;
    return t_vector_mutate_stack.at(static_cast<std::size_t>(t_vector_mutate_depth - 1)) != 0 ? 1
                                                                                              : 0;
}

// ── FlatHashTable::create / destroy ──
// Strong defs used to live only in aura_jit_runtime.cpp (JIT SOs).
// evaluator_primitives_* in libaura_test_objects.so call create() for
// every query: hash; CI x86_64 mold --as-needed then strips the JIT
// lib and load fails:
//   undefined symbol: _ZN13FlatHashTable6createEm
// SSOT here (libaura_tl_arena.so) so the evaluator SO always resolves
// them. rebuild() stays in aura_jit_runtime.cpp and calls create().
static constexpr std::uint8_t kHashEmptySlot = 0xFF; // hash_meta.h kEmptySlot

// ── Issue #5738: Process-wide RegionHeap SSOT ──
// Intentionally immortal heap singleton: avoids static-destructor order races
// between libaura_tl_arena.so, libaura_test_objects.so, and ~Evaluator /
// cleanup_aot_state (which call FlatHashTable::destroy / RegionMemoryResource
// during process teardown). Reachable via static pointer so LSan ignores it.
extern "C" void* aura_region_heap_global_ptr() noexcept {
    static aura::region_heap::RegionHeap* g_region_heap = new aura::region_heap::RegionHeap();
    return g_region_heap;
}

extern "C" void* aura_escape_state_global_ptr() noexcept {
    static aura::escape::GlobalEscapeState* g_escape_state = new aura::escape::GlobalEscapeState();
    return g_escape_state;
}

FlatHashTable* FlatHashTable::create(uint64_t cap) {
    const std::size_t bytes = static_cast<std::size_t>(total_bytes(cap));
    auto* ht = static_cast<FlatHashTable*>(
        aura::region_heap::global_heap().alloc(bytes, ::aura::scale::kBits16));
    if (!ht)
        return nullptr;
    ht->capacity = cap;
    ht->size = 0;
    ht->tombstones() = 0;
    auto* meta = ht->metadata();
    for (uint64_t i = 0; i < cap; ++i)
        meta[i] = kHashEmptySlot;
    auto* k = ht->keys();
    for (uint64_t i = 0; i < cap; ++i)
        k[i] = 0;
    auto* v = ht->values();
    for (uint64_t i = 0; i < cap; ++i)
        v[i] = 0;
    return ht;
}

void FlatHashTable::destroy(FlatHashTable* ht) {
    if (!ht)
        return;
    auto& rheap = aura::region_heap::global_heap();
    if (rheap.is_destroyed())
        return;
    const std::size_t bytes = static_cast<std::size_t>(total_bytes(ht->capacity));
    rheap.free_sized(ht, bytes);
}

extern "C" std::size_t aura_gc_evacuate_sparse_hash_tables(std::size_t max_objs) noexcept {
    // Issue #6008: registry mutations are serialized process-wide (recursive
    // so the GC caller already holding the same mutex re-enters safely).
    // Caller holds the STW safepoint (#5738).
    const std::scoped_lock registry_lock(aura_hash_registry_mutex());
    // Drain one sparsest L2 region at a time into fuller partial regions so
    // evacuated objects never ping-pong and the source region empties cleanly.
    auto& rheap = aura::region_heap::global_heap();
    std::size_t moved = 0;
    const int max_rounds = max_objs > ::aura::scale::kOneTwentyEight
                               ? static_cast<int>(::aura::scale::kOneTwentyEight)
                               : static_cast<int>(::aura::scale::kBits32);
    for (int rounds = 0; rounds < max_rounds && moved < max_objs; ++rounds) {
        const auto* src_reg = rheap.pick_sparse_evacuation_source();
        if (!src_reg)
            break;
        std::size_t moved_this_round = 0;
        for (std::size_t idx = 0; idx < g_hash_tables.size() && moved < max_objs; ++idx) {
            FlatHashTable* ht = g_hash_tables[idx];
            if (!ht || !rheap.ptr_in_region(ht, src_reg))
                continue;
            const std::size_t bytes =
                static_cast<std::size_t>(FlatHashTable::total_bytes(ht->capacity));
            auto* dst = static_cast<FlatHashTable*>(rheap.alloc_prefer_dense(bytes, src_reg));
            if (!dst)
                break;
            std::memcpy(dst, ht, bytes);
            g_hash_tables[idx] = dst;
            rheap.free_sized(ht, bytes);
            ++moved;
            ++moved_this_round;
        }
        if (moved_this_round == 0)
            break;
    }
    if (moved > 0)
        rheap.note_evacuation(static_cast<std::uint64_t>(moved));
    return moved;
}

// Issue #5519: a published hash table cannot be freed at the grow point -
// a reader may still hold the old FlatHashTable* after dropping its read
// lock (OpHashRef / hash-ref drop it around aura_hash_key_eq). Retire the
// block instead and free it at the next stop-the-world safepoint (the GC
// collector's ScopedSafepoint) or at runtime reset, when no mutator runs.
namespace {
std::mutex g_retired_hash_mtx;
std::vector<FlatHashTable*> g_retired_hash_blocks;
} // namespace

extern "C" void aura_retire_hash_table(FlatHashTable* table) {
    if (table == nullptr)
        return;
    std::scoped_lock<std::mutex> lock(g_retired_hash_mtx);
    g_retired_hash_blocks.push_back(table);
}

namespace {
std::size_t drain_retired_hash_tables_impl() noexcept {
    std::vector<FlatHashTable*> retired;
    {
        std::scoped_lock<std::mutex> lock(g_retired_hash_mtx);
        retired.swap(g_retired_hash_blocks);
    }
    for (FlatHashTable* table : retired)
        FlatHashTable::destroy(table);
    return retired.size();
}
} // namespace

extern "C" std::size_t aura_drain_retired_hash_tables() {
    return drain_retired_hash_tables_impl();
}

extern "C" std::size_t aura_retired_hash_table_count() {
    std::scoped_lock<std::mutex> lock(g_retired_hash_mtx);
    return g_retired_hash_blocks.size();
}
namespace {
struct RetiredHashSafepointHookInit {
    RetiredHashSafepointHookInit() noexcept {
        // Internal linkage: never interposed by the fiber-only weak symbol.
        aura::gc_hooks::g_safepoint_exit_hook.store(&drain_retired_hash_tables_impl,
                                                    std::memory_order_release);
    }
};
RetiredHashSafepointHookInit g_retired_hash_safepoint_hook_init;
} // namespace

extern "C" std::uint64_t aura_pair_capacity_exhausted_total() {
    return g_pair_capacity_exhausted.load(std::memory_order_relaxed);
}

// ── Live AOT env / linear / table-epoch C ABI ──
// Same load-order class as aura_set_aot_metrics. Strong defs used to
// live only in aura_jit_bridge.cpp / the light stub; libaura_test_objects.so
// then failed (CI mold --as-needed):
//   undefined symbol: aura_aot_func_table_epoch
//   undefined symbol: aura_set_aot_live_env_frame_version
//   undefined symbol: aura_get_aot_live_linear_state_fingerprint
// SSOT here so the evaluator / HotUpdateRegistry TUs always resolve
// them. Full JIT (aura_jit_bridge.cpp) fetch_adds the same
// g_aot_table_epoch object; do NOT weak-stub these in
// runtime_bridge_stub.cpp (would preempt this pointer).
std::atomic<std::uint64_t> g_aot_table_epoch{1};
// Issue #3267: one packed word is the live-bridge SSOT.
// Layout: [env_frame_version : 56][linear_fingerprint : 8].
// env_generation_ is a compact/truncate counter; 56 bits is ample.
// Existing aura_set/get_aot_live_* wrappers CAS/load this word so
// a reader of the combined getter cannot observe a torn pair.
static std::atomic<std::uint64_t> g_aot_live_bridge_state{0};
static constexpr std::uint64_t kLiveBridgeLinMask = 0xffu;
static constexpr unsigned kLiveBridgeVerShift = 8;

static std::uint64_t pack_live_bridge_state(std::uint64_t version, std::uint8_t lin) noexcept {
    return (version << kLiveBridgeVerShift) | static_cast<std::uint64_t>(lin);
}

extern "C" std::uint64_t aura_aot_func_table_epoch(void) {
    return g_aot_table_epoch.load(std::memory_order_acquire);
}

// Fallback bump when no JIT SO is loaded. Full JIT's strong
// aura_aot_bump_func_table_epoch (slot invalidate / notify) interposes
// via ELF prepend. Light tests use this fetch_add on the same atomic
// the getter reads. Weak: test_ir / asan-build compile runtime_ssot.cpp
// AND aura_jit_bridge.cpp as objects in one executable — two strong
// defs were `duplicate symbol: aura_aot_bump_func_table_epoch`.
extern "C" __attribute__((weak)) void aura_aot_bump_func_table_epoch(void) {
    g_aot_table_epoch.fetch_add(1, std::memory_order_acq_rel);
}

extern "C" void aura_set_aot_live_bridge_state(std::uint64_t version, std::uint8_t max_lin) {
    g_aot_live_bridge_state.store(pack_live_bridge_state(version, max_lin),
                                  std::memory_order_release);
}

extern "C" void aura_get_aot_live_bridge_state(std::uint64_t* out_version, std::uint8_t* out_lin) {
    const auto packed = g_aot_live_bridge_state.load(std::memory_order_acquire);
    if (out_version)
        *out_version = packed >> kLiveBridgeVerShift;
    if (out_lin)
        *out_lin = static_cast<std::uint8_t>(packed & kLiveBridgeLinMask);
}

extern "C" void aura_set_aot_live_env_frame_version(std::uint64_t v) {
    auto old = g_aot_live_bridge_state.load(std::memory_order_relaxed);
    while (!g_aot_live_bridge_state.compare_exchange_weak(
        old, pack_live_bridge_state(v, static_cast<std::uint8_t>(old & kLiveBridgeLinMask)),
        std::memory_order_release, std::memory_order_relaxed)) {
    }
}

extern "C" std::uint64_t aura_get_aot_live_env_frame_version(void) {
    return g_aot_live_bridge_state.load(std::memory_order_acquire) >> kLiveBridgeVerShift;
}

extern "C" void aura_set_aot_live_linear_state_fingerprint(std::uint8_t v) {
    auto old = g_aot_live_bridge_state.load(std::memory_order_relaxed);
    while (!g_aot_live_bridge_state.compare_exchange_weak(
        old, pack_live_bridge_state(old >> kLiveBridgeVerShift, v), std::memory_order_release,
        std::memory_order_relaxed)) {
    }
}

extern "C" std::uint8_t aura_get_aot_live_linear_state_fingerprint(void) {
    return static_cast<std::uint8_t>(g_aot_live_bridge_state.load(std::memory_order_acquire) &
                                     kLiveBridgeLinMask);
}

// ── Current-fiber-id hook (Issue #195) ──
// SSOT lives here (libaura_tl_arena.so) so libaura_test_objects.so
// (which NEEDED-links libaura_tl_arena.so) resolves
// aura_set_current_fiber_id_fn at load time without depending on the
// JIT SOs. Same class of bug as g_pair_slots: when the definition
// lives only in aura_jit_runtime.cpp (JIT SOs), aura_test_objects has
// an undefined symbol that x86_64 glibc refuses to resolve from a
// later-loaded DSO at load time:
//   symbol lookup error: libaura_test_objects.so: undefined symbol: aura_set_current_fiber_id_fn
// (mold --as-needed strips the JIT lib from test_issue_* binaries
// that don't directly reference it).
static aura_fiber_id_fn_t g_current_fiber_id_fn = nullptr;

extern "C" void aura_set_current_fiber_id_fn(aura_fiber_id_fn_t fn) {
    g_current_fiber_id_fn = fn;
}
extern "C" aura_fiber_id_fn_t aura_get_current_fiber_id_fn() {
    return g_current_fiber_id_fn;
}

// ── AOT metrics pointer (Issue #1368) ──
// Same load-order class as aura_set_current_fiber_id_fn. Strong
// definition used to live only in aura_jit_bridge.cpp / the light
// stub; libaura_test_objects.so then failed:
//   undefined symbol: aura_set_aot_metrics
static aura::compiler::CompilerMetrics* g_aot_metrics = nullptr;
static std::atomic<std::uint64_t> g_aot_metrics_lazy_init_total{0};
static std::atomic<std::uint64_t> g_aot_metrics_explicit_sets{0};

extern "C" void aura_set_aot_metrics(aura::compiler::CompilerMetrics* m) {
    g_aot_metrics = m;
    if (m)
        g_aot_metrics_explicit_sets.fetch_add(1, std::memory_order_relaxed);
}

extern "C" void aura_ensure_aot_metrics(void* metrics) {
    if (!metrics)
        return;
    if (g_aot_metrics == nullptr) {
        g_aot_metrics = static_cast<aura::compiler::CompilerMetrics*>(metrics);
        g_aot_metrics_lazy_init_total.fetch_add(1, std::memory_order_relaxed);
    }
}

extern "C" void* aura_get_aot_metrics(void) {
    return g_aot_metrics;
}

// Issue #3177 follow-up (ASAN stack-use-after-scope): clear the
// process-wide g_aot_metrics pointer iff it currently points to
// `metrics`. Called from Evaluator's destructor before
// aura_cleanup_aot_state — CompilerService declares `evaluator_`
// before `metrics_` (service.ixx ~11503 / ~13793), so C++ destroys
// `metrics_` FIRST (reverse declaration order). By the time
// ~Evaluator() runs, the metrics object is already dead.
// aura_cleanup_aot_state → aot_invalidate_all_stale_slots_for_eval_impl
// calls aot_metrics() (reads g_aot_metrics) and bumps
// aot_reload_fall_back_slot_invalidate_total via fetch_add on dead
// stack memory — ASan catches this as stack-use-after-scope at
// aura_jit_bridge.cpp:2124. Clearing g_aot_metrics before
// aura_cleanup_aot_state makes the metric bumps short-circuit on
// nullptr. The pointer comparison avoids clobbering a still-live
// pointer (e.g. when nested CompilerService shares the global).
extern "C" void aura_clear_aot_metrics_for_eval(void* metrics) {
    if (!metrics)
        return;
    if (g_aot_metrics == static_cast<aura::compiler::CompilerMetrics*>(metrics))
        g_aot_metrics = nullptr;
}

extern "C" std::uint64_t aura_aot_metrics_lazy_init_total(void) {
    return g_aot_metrics_lazy_init_total.load(std::memory_order_relaxed);
}

extern "C" std::uint64_t aura_aot_metrics_explicit_sets_total(void) {
    return g_aot_metrics_explicit_sets.load(std::memory_order_relaxed);
}

// ── StormLevel C ABI (Issue #2094) ──
// Fallback bitmask when no JIT registry has registered yet (Shape=bit0).
static std::uint8_t (*g_storm_get)(void) = nullptr;
static void (*g_storm_set_shape)(int) = nullptr;
static std::atomic<std::uint8_t> g_storm_fallback{0};

extern "C" void aura_register_storm_c_abi(std::uint8_t (*get)(void), void (*set_shape)(int)) {
    g_storm_get = get;
    g_storm_set_shape = set_shape;
}

extern "C" std::uint8_t aura_hot_update_current_storm_level(void) {
    if (g_storm_get)
        return g_storm_get();
    return g_storm_fallback.load(std::memory_order_relaxed);
}

extern "C" void aura_hot_update_set_shape_storm_active(int active) {
    if (g_storm_set_shape) {
        g_storm_set_shape(active);
        return;
    }
    if (active)
        g_storm_fallback.fetch_or(1, std::memory_order_relaxed);
    else
        g_storm_fallback.fetch_and(static_cast<std::uint8_t>(~1u), std::memory_order_relaxed);
}

// ── AOT slot / per-eval map C ABI ──
// Full JIT registers the real slot table. Light stub leaves these
// null so count/inject stay no-op unless the full bridge is loaded.
static std::size_t (*g_aot_count_behind)(void) = nullptr;
static void (*g_aot_inject)(std::int64_t) = nullptr;
static void (*g_aot_clear_slot)(std::int64_t) = nullptr;
static std::size_t (*g_aot_invalidate)(void*) = nullptr;
static std::uint64_t (*g_aot_map_size)(void) = nullptr;

extern "C" void aura_register_aot_slot_c_abi(std::size_t (*count_behind)(void),
                                             void (*inject)(std::int64_t),
                                             void (*clear_slot)(std::int64_t),
                                             std::size_t (*invalidate)(void*),
                                             std::uint64_t (*map_size)(void)) {
    g_aot_count_behind = count_behind;
    g_aot_inject = inject;
    g_aot_clear_slot = clear_slot;
    g_aot_invalidate = invalidate;
    g_aot_map_size = map_size;
}

extern "C" std::size_t aura_aot_count_live_generation_behind_slots(void) {
    return g_aot_count_behind ? g_aot_count_behind() : 0;
}

extern "C" void aura_aot_inject_live_stale_slot_for_test(std::int64_t func_id) {
    if (g_aot_inject)
        g_aot_inject(func_id);
}

extern "C" void aura_aot_clear_slot_for_test(std::int64_t func_id) {
    if (g_aot_clear_slot)
        g_aot_clear_slot(func_id);
}

extern "C" std::size_t aura_aot_invalidate_all_stale_slots_for_eval(void* eval_ptr) {
    return g_aot_invalidate ? g_aot_invalidate(eval_ptr) : 0;
}

extern "C" std::uint64_t aura_aot_state_map_size(void) {
    return g_aot_map_size ? g_aot_map_size() : 0;
}

// ── Epoch-invariant mode (Issue #2304 / #2501) ──
// Weak stubs in libaura_test_objects.so used to no-op set/get, so
// test_epoch_invariant_* never left mode=0. SSOT here so the setter
// is always live; the full JIT walk reads this same value.
static std::atomic<int> g_epoch_invariant_mode{0};

extern "C" void aura_set_epoch_invariant_mode(int mode) {
    if (mode < 0)
        mode = 0;
    if (mode > 2)
        mode = 2;
    g_epoch_invariant_mode.store(mode, std::memory_order_relaxed);
}

extern "C" int aura_epoch_invariant_mode(void) {
    return g_epoch_invariant_mode.load(std::memory_order_relaxed);
}

static std::atomic<std::uint64_t> g_epoch_invariant_violation_total{0};
static std::atomic<std::uint64_t> g_epoch_invariant_walks_total{0};
static std::atomic<std::uint64_t> g_epoch_invariant_slot_stale_total{0};
static std::atomic<std::uint64_t> g_epoch_invariant_closure_must_deopt_total{0};
// Issue #3540: sid-stale marks from the existing epoch-invariant walk
// (append END per #2906). Distinct from closure-must-deopt (epoch side).
inline constexpr int kEpochInvariantSidStaleIssue = 3540;
static std::atomic<std::uint64_t> g_epoch_invariant_sid_stale_total{0};

extern "C" void aura_epoch_invariant_note_walk(std::uint64_t violations) noexcept {
    g_epoch_invariant_walks_total.fetch_add(1, std::memory_order_relaxed);
    if (violations > 0)
        g_epoch_invariant_violation_total.fetch_add(violations, std::memory_order_relaxed);
}

extern "C" void aura_epoch_invariant_note_slot_stale(std::uint64_t n) noexcept {
    if (n > 0)
        g_epoch_invariant_slot_stale_total.fetch_add(n, std::memory_order_relaxed);
}

extern "C" void aura_epoch_invariant_note_closure_must_deopt(std::uint64_t n) noexcept {
    if (n > 0)
        g_epoch_invariant_closure_must_deopt_total.fetch_add(n, std::memory_order_relaxed);
}

extern "C" void aura_epoch_invariant_note_sid_stale(std::uint64_t n) noexcept {
    if (n > 0)
        g_epoch_invariant_sid_stale_total.fetch_add(n, std::memory_order_relaxed);
}

extern "C" std::uint64_t aura_epoch_invariant_violation_total_v_read(void) {
    return g_epoch_invariant_violation_total.load(std::memory_order_relaxed);
}

extern "C" std::uint64_t aura_epoch_invariant_walks_total_v_read(void) {
    return g_epoch_invariant_walks_total.load(std::memory_order_relaxed);
}

extern "C" std::uint64_t aura_epoch_invariant_slot_stale_total_v_read(void) {
    return g_epoch_invariant_slot_stale_total.load(std::memory_order_relaxed);
}

extern "C" std::uint64_t aura_epoch_invariant_closure_must_deopt_total_v_read(void) {
    return g_epoch_invariant_closure_must_deopt_total.load(std::memory_order_relaxed);
}

extern "C" std::uint64_t aura_epoch_invariant_sid_stale_total_v_read(void) {
    return g_epoch_invariant_sid_stale_total.load(std::memory_order_relaxed);
}

extern "C" int aura_epoch_invariant_sid_stale_issue(void) {
    return kEpochInvariantSidStaleIssue;
}

static std::size_t (*g_must_deopt_stale)(void) = nullptr;

extern "C" void aura_register_epoch_must_deopt_fn(std::size_t (*fn)(void)) {
    g_must_deopt_stale = fn;
}

extern "C" std::size_t aura_epoch_invariant_must_deopt_stale_live_closures(void) {
    return g_must_deopt_stale ? g_must_deopt_stale() : 0;
}

// Issue #1998 / B-024: C accessor so tests need not name std::vector.
// Issue #4755: reads the vector under the same process-global mutex as the
// push path (a concurrent realloc would otherwise be read mid-move).
extern "C" size_t aura_g_owned_pair_slots_size() {
    std::scoped_lock<std::mutex> owned(g_owned_pair_slots_mtx);
    return g_owned_pair_slots_.size();
}

namespace {
struct PairSlotCleanup : ::aura::core::NoCopy {
    ~PairSlotCleanup() {
        // Issue #4755: walk and clear under the registry mutex so the
        // iteration cannot observe a concurrent push_back's realloc.
        std::scoped_lock<std::mutex> owned(g_owned_pair_slots_mtx);
        for (auto* p : g_owned_pair_slots_) {
            ::aura::core::c_free(p);
        }
        g_owned_pair_slots_.clear();
        // Issue #898: JIT cons slabs are not on g_owned_pair_slots_.
        free_pair_slabs();
        (void)aura_drain_retired_hash_tables(); // Issue #5519
    }
};
[[maybe_unused]] PairSlotCleanup g_pair_slot_cleanup;
} // namespace
