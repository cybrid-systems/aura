// runtime_shared.h — Shared types for Aura runtime (JIT + evaluator + native)
// Used by aura_jit_runtime.cpp, evaluator partition TUs, runtime.c
#pragma once

#include <cstdint>
#include <cstddef>
#include <atomic>
#include <mutex>
#include <vector>

#include "compiler/gc_heap_registry.hh"

// Issue #6008: the hash registry (g_hash_tables / g_hash_tenants) is
// process-global, so every Evaluator must serialize on the SAME mutex.
// This is a recursive mutex because GC/mint helpers re-enter the registry
// while holding it.
std::recursive_mutex& aura_hash_registry_mutex() noexcept;
// Issue #6065: 64-way sharded per-table mutex for hot hash ops (hash-ref,
// hash-set!, hash-has-key?, hash-length, hash-remove!). Canonical lock order:
//   aura_hash_registry_mutex() -> aura_hash_shard_mutex(hidx) -> alloc_storage_lock_
std::recursive_mutex& aura_hash_shard_mutex(std::size_t hidx) noexcept;

// Per-Evaluator member wrapper for the process-global mutex. Existing
// `std::scoped_lock lock(hash_tables_mtx_)` call sites keep their shape but
// now all instances lock the one process-wide recursive mutex.
struct AuraHashRegistryMutex {
    void lock() { aura_hash_registry_mutex().lock(); }
    void unlock() noexcept { aura_hash_registry_mutex().unlock(); }
    bool try_lock() { return aura_hash_registry_mutex().try_lock(); }
};

// ── PairSlot: unified pair storage format ──
// Replaces separate g_pair_cars/g_pair_cdrs or evaluator's Pair struct.
// Issue #898: the process table is a segmented, non-moving index of
// PairSlot* (arena or heap). Readers acquire-load one cell. cons does
// not take the workspace write lock.
struct PairSlot {
    int64_t car;
    int64_t cdr;
};

// Fixed segment table (#898). Published PairSegment objects never move,
// so car/cdr does not take the workspace lock to protect against realloc.
// Tenant stamps share the segment. Soft/Off still does not load them
// (#4093); the face probe stays in front of the stamp load.
class PairTenantTable;

class PairSlotTable {
public:
    PairSlot* operator[](std::size_t id);
    std::size_t size() const;
    // Claim the next index, clear a stale tenant, release-publish slot.
    // Returns the index, or -1 if the segment directory is exhausted.
    std::int64_t push_back(PairSlot* slot);
    // Release-store into an index the caller already claimed.
    void store(std::size_t id, PairSlot* slot);
    void clear();
    // Issue #5518: hand a scoped id back. Clears the cell only if it still
    // holds expect (a concurrent mirror may own the index), drops the
    // tenant stamp, and recycles the id. Returns true when the cell was
    // cleared. Only ids whose last reference died with the scope may be
    // released: the arena scope is the escape contract.
    bool release(std::size_t id, PairSlot* expect);
    void stamp_tenant(std::size_t id, std::uint64_t tenant);
    std::uint64_t load_tenant(std::size_t id) const;

private:
    friend class PairTenantTable;
    std::atomic<std::uint64_t> high_water_{0};
};

// Parallel owner stamps (#4057). Same index space as PairSlotTable.
// operator[] returns a proxy so `g_pair_slot_tenants[id] = tenant` still
// compiles, and a read converts to the stamped uint64_t (0 if short).
class PairTenantTable {
public:
    class Ref {
    public:
        Ref(PairTenantTable* table, std::size_t id, std::uint64_t snap) noexcept
            : table_(table)
            , id_(id)
            , snap_(snap) {}
        operator std::uint64_t() const noexcept { return snap_; }
        Ref& operator=(std::uint64_t tenant);

    private:
        PairTenantTable* table_;
        std::size_t id_;
        std::uint64_t snap_;
    };

    Ref operator[](std::size_t id);
    std::size_t size() const;
    void push_back(std::uint64_t tenant);
    // Grow-only. New indices read as 0 (segment cells start at 0).
    // Does not shrink: a shrink would hide a concurrent stamp (#898).
    void resize(std::size_t n, std::uint64_t fill);
    void clear();

private:
    std::atomic<std::uint64_t> size_{0};
};

// Issue #898: thread-local PairSlot slab. One malloc per slab, linked
// once for process-exit free. The cons hot path does not push each
// slot onto g_owned_pair_slots_.
extern "C" PairSlot* aura_pair_tls_bump();
// Issue #4571 (L2): address of the fixed segment directory
// (std::atomic<PairSegment*>[kPairMaxSegs], never moves). Each segment
// starts with kPairSegSlots atomic PairSlot* cells. The JIT bakes this
// address into inline car/cdr; layout is static_asserted in runtime_ssot.cpp.
extern "C" void* aura_pair_seg_dir_base();
extern "C" std::uint64_t aura_pair_slab_publish_count();

// ── TL Arena (thread-local bump allocator) ──
// Issue #1359: default was 64MB *eager* malloc per thread → 100 fibers = 6.4GB.
// Initial capacity is 1MB (or AURA_TL_ARENA_INITIAL_MB); growth doubles as needed.
struct TLarena {
    uint8_t* base = nullptr;
    size_t offset = 0;
    // 0 = resolve to kDefaultCapacity (or env) on first init/alloc.
    size_t capacity = 0;
    static constexpr size_t kDefaultCapacity = 1024uz * 1024; // 1MB (#1359)
    // Issue #3265: external mark stack so pop does not read arena memory
    // (intervening allocs used to scramble offset). Soft unmatched pop
    // is a no-op (zero extra); Full contract_assert.
    static constexpr unsigned kMaxMarks = 8;
    size_t marks[kMaxMarks]{};
    unsigned mark_depth = 0;

    // Issue #5518: pair ids minted from this arena inside an arena scope
    // (tl_arena_push .. tl_arena_pop) are chained here so the pop can hand
    // the ids back to the pair table instead of burning them for the life
    // of the process. The recs are bump-allocated from this same arena, so
    // tracking costs no malloc and dies with the scope. Only scoped
    // allocations are tracked: an unscoped arena cons keeps the old
    // "valid until process exit" contract.
    struct PairIdRec {
        std::uint64_t id;
        PairSlot* slot;
        PairIdRec* prev;
    };
    PairIdRec* pair_rec_head = nullptr;
    PairIdRec* pair_rec_marks[kMaxMarks]{};
    // Recycled ids this thread can hand out without touching the global
    // pool. Batch hand-off keeps a cons that reuses an id lock-free.
    static constexpr std::uint32_t kFreeBatch = 1024;
    std::uint64_t free_ids[kFreeBatch]{};
    std::uint32_t free_n = 0;
};

// Issue #5518: sentinel for "no recycled pair id available" (ids are
// 57-bit, so the all-ones value is outside the space).
inline constexpr std::uint64_t kNoRecycledPairId = ~std::uint64_t{0};

// Per-thread global arena instance
extern __thread TLarena g_tl_arena;

// ── Shared pair storage (used by JIT runtime + IR interpreter) ──
// Segmented non-moving index (#898). Evaluator's car/cdr primitives check
// this as fallback when the id is past the evaluator-local pairs_ vector.
extern PairSlotTable g_pair_slots;
// Heap-owned pair slots from the IR MakePair mirror (one pointer per
// interpreter cons). Process-exit cleanup frees them. The JIT cons hot
// path does not push here; its slabs are aura_pair_tls_bump() (#898).
//
// Issue #4755: the registry is PROCESS-GLOBAL, so its guard must be too.
// It used to rely on aura_lock_workspace_write() alone, and that hook is
// not a process-wide lock: it binds to ONE Evaluator at a time
// (g_lock_hooks.user_data is a single slot re-bound per service), and
// lock_workspace_unique() ADOPTS any Workspace depth this thread already
// holds (#4270) without upgrading it. Two fiber bodies evaluating under a
// shared workspace hold therefore both "took" the write lock and both ran
// push_back into this vector: the two reallocs free each other's buffer
// (glibc double free / ASan heap-use-after-free in run_function). Every
// reader/writer of g_owned_pair_slots_ takes g_owned_pair_slots_mtx.
extern std::vector<PairSlot*> g_owned_pair_slots_;
extern std::mutex g_owned_pair_slots_mtx;

// Issue #4057: owner-principal stamps parallel to g_pair_slots (entry i is
// the capability tenant that allocated g_pair_slots[i] via aura_alloc_pair /
// aura_alloc_pair_arena; 0 = unstamped legacy slot). Definition lives in
// runtime_ssot.cpp next to g_pair_slots (same SSOT link-order class:
// readers in libaura_test_objects.so and the JIT SOs must resolve the same
// table). set-car!/set-cdr! compare this stamp against the caller principal
// under the production face before touching the process-level slot;
// index-guarded reads treat a short table as unstamped (fail-closed).
extern PairTenantTable g_pair_slot_tenants;

// Issue #4093: owner-principal stamps parallel to g_hash_tables (entry i is
// the capability tenant that allocated g_hash_tables[i]; 0 = unstamped
// legacy table). Definition lives in runtime_ssot.cpp next to g_hash_tables
// (same SSOT link-order class). The JIT hash gate compares this stamp
// against the caller principal under the production face before touching
// the process-level table; index-guarded reads treat a short array as
// unstamped (fail-closed under Strict / multi-tenant). g_cell_tenants
// stays file-local to aura_jit_runtime.cpp next to the static g_cell_heap.
extern std::vector<std::uint64_t> g_hash_tenants;

// Issue #5737: type-precise GC object layout classification (out-of-band 1-byte
// side tags so Pair/FlatHashTable sizes and ABI stay unchanged).
//   NoPointers: strings, bytes, f64vector, numeric/immediate vectors, all-imm hashes.
//   Pairs:      cons cells (fast inline cdr tail-chasing).
//   Mixed:      conservative scan of all pointer slots.
enum class GcObjLayout : std::uint8_t {
    NoPointers = 0,
    Pairs = 1,
    Mixed = 2,
};

inline constexpr std::uint8_t kHashLayoutMixed = 0u;
inline constexpr std::uint8_t kHashLayoutKeysNoPtr = 1u;
inline constexpr std::uint8_t kHashLayoutValsNoPtr = 2u;
inline constexpr std::uint8_t kHashLayoutAllNoPtr = 3u;

// Fast ABI-3 bit test: true iff raw tagged EvalValue cannot reference any GC-swept
// heap slot (normal fixnum < 2^40, bool, void, unspecified, symbol, char, primitive, module).
// Strings (ImmKind 9 / 0x27), boxed floats (ImmKind 8 / 0x23), channel fixnums (>= 2^40),
// and heap Refs (Pair/Closure/Cell/Vector/Hash/Error/Opaque/Linear/Keyword/ImmHash) return false.
[[nodiscard]] inline constexpr bool gc_raw_is_no_pointer_imm(std::int64_t raw) noexcept {
    // Bit tests on the unsigned image (bugprone-signed-bitwise); raw / 2 on an
    // even raw is the arithmetic shift, so negative fixnums stay below 2^40.
    const auto u = static_cast<std::uint64_t>(raw);
    if ((u & 1ULL) == 0ULL)
        return (raw / 2) < static_cast<std::int64_t>(std::uint64_t{1} << 40U);
    if ((u & 3ULL) == 3ULL) {
        const auto low8 = u & 0xFFULL;
        return low8 != 0x23ULL &&
               low8 != 0x27ULL; // AURA_FLOAT_LOW8 (0x23), AURA_STRING_LOW8 (0x27)
    }
    const auto rtype = (u >> 2U) & 0xFULL;
    return rtype == 5ULL || rtype == 7ULL; // RefPrimitive (5), RefModule (7)
}

// Issue #6065: lock-free layout flag accessors backed by paged HashTableStore
// (declared after HashTableStore below). The store slot is the layout SSOT.
void aura_hash_set_layout_flags(std::size_t hidx, std::uint8_t flags) noexcept;
void aura_hash_note_kv_layout(std::size_t hidx, std::int64_t key_raw,
                              std::int64_t val_raw) noexcept;

// Issue #4110: the stamp every g_hash_tables.push_back site owes the array
// above, as one SSOT helper (the #4093 vector-constructor shape; runtime_ssot
// comments the contract "stamped at every g_hash_tables.push_back alloc
// site"). Callers invoke it immediately after the push; the back slot IS
// the pushed table. Definition in runtime_ssot.cpp (same link-order class).
void aura_hash_stamp_new_table_owner();

// Issue #5190: a hash minted for a local table starts unpublished. hash-set!
// / hash-remove! on that table do not need the Mutate capability. Storing the
// hash into a workspace root (top-level or module binding, a cell that is
// already a root, a published container, a fiber result) marks it reachable;
// in-place writes then need Mutate again. An index this vector has not been
// told about is reachable (fail closed).
extern "C" void aura_hash_mark_local(std::uint64_t hidx);
extern "C" void aura_hash_mark_workspace_reachable(std::uint64_t hidx);
extern "C" int aura_hash_is_workspace_reachable(std::uint64_t hidx);

// The dispatch Mutate choke does not see the hash argument. Callers that
// are about to invoke hash-set! / hash-remove! push the target value
// (tagged ref or the JIT hidx<<6 form; the index is in the high bits).
// Nested pushes restore the previous target. No pushed target, or a
// target this vector calls reachable, keeps the normal Mutate check.
extern "C" void aura_hash_mutate_operand_push(std::int64_t hash_val);
extern "C" void aura_hash_mutate_operand_pop();
extern "C" int aura_hash_mutate_operand_is_unpublished();

// Issue #5195: the same dispatch-argument channel for vector-set! /
// vector-fill!. The caller classifies the target (1 = not reachable from a
// workspace, 0 = published) so require_effect can skip the Mutate grant for
// a local vector build without re-reading the vector heap under a lock.
extern "C" void aura_vector_mutate_operand_push(int unpublished);
extern "C" void aura_vector_mutate_operand_pop();
extern "C" int aura_vector_mutate_operand_is_unpublished();

// Issue #4036/#4093: owner-Evaluator principal hook (strong def in
// service.ixx; weak stub in aura_jit_prim_dispatch_stub.cpp; unwired → 0).
// Declared here for the hash-alloc stamp sites outside aura_jit_runtime.cpp
// (same wiring class as the strong owner require_effect hook).
extern "C" std::uint64_t aura_jit_owner_capability_tenant(void) noexcept;

// ── Float-pool reclaim (the string/hash slot-reclaim face for boxed floats) ──
// SSOT definitions in aura_jit_runtime.cpp. The per-Evaluator reclaim
// (evaluator_gc.cpp) marks the slots live values reference, then releases the
// dead ones this owner minted. Owner / mint hooks: strong defs in service.ixx,
// weak stubs in aura_jit_prim_dispatch_stub.cpp / test_concurrent_stubs.cpp.
extern "C" std::uint64_t aura_jit_float_owner_tenant(void) noexcept;
extern "C" void aura_jit_note_float_mint(void) noexcept;
extern "C" std::uint64_t aura_jit_float_pool_size();
extern "C" void aura_float_pool_free_snapshot(std::vector<std::uint8_t>& out);
extern "C" std::uint64_t aura_float_pool_high_water();
extern "C" std::uint64_t aura_float_pool_mint_limit();
struct AuraPoolSweepWindow {
    std::uint64_t mint_limit = 0;
    std::uint64_t owner_tenant = 0;
    std::size_t begin_idx = 0;
    std::size_t end_idx = 0;
};
extern "C" std::uint64_t
aura_float_pool_release_unmarked(const aura::compiler::GcMarkArray& seen,
                                 const std::vector<std::uint8_t>& free_at_mark,
                                 AuraPoolSweepWindow window);
// Issue #5715: bounded-range float pool sweep for incremental GC slices.
extern "C" std::uint64_t
aura_float_pool_release_unmarked_range(const aura::compiler::GcMarkArray& seen,
                                       const std::vector<std::uint8_t>& free_at_mark,
                                       AuraPoolSweepWindow window, std::uint64_t* out_freed);

// Issue #6013: JIT string pool bounded reclaim. Slot 0+ indexes are encoded
// in v2 string values; the evaluator GC marks JIT roots/JIT pair slots into
// seen_jit_string and releases the dead slots below the snapshot high-water.
extern "C" std::uint64_t aura_jit_pool_size();
extern "C" void aura_jit_string_pool_free_snapshot(std::vector<std::uint8_t>& out);
extern "C" std::uint64_t aura_jit_string_pool_mint_limit();
extern "C" std::uint64_t
aura_jit_string_pool_release_unmarked_range(const aura::compiler::GcMarkArray& seen,
                                            const std::vector<std::uint8_t>& free_at_mark,
                                            AuraPoolSweepWindow window, std::uint64_t* out_freed);
// Issue #6109: refresh mint_serial on a live JIT string pool slot after
// storing it into a registered root slot so concurrent GC sweep cannot
// reclaim it across the JIT/evaluator boundary.
extern "C" void aura_jit_string_pool_touch(std::int64_t val) noexcept;

// Issue #5715: process-wide SATB write-barrier hook for incremental tri-color GC.
// SSOT definitions live in runtime_ssot.cpp (libaura_tl_arena.so).
extern std::atomic<std::uint32_t> g_aura_gc_satb_active;
extern "C" void aura_gc_satb_record_slow(std::int64_t raw_val) noexcept;
extern "C" void aura_gc_satb_drain(std::vector<std::int64_t>& out);

// Issue #5736: one flag word for every write barrier. The hot path loads
// this once. A slow path then dispatches. kCard is armed while sticky-mark-bit
// generational mode (#5744, AURA_GC_STICKY=1) holds live old marks.
inline constexpr std::uint32_t kAuraGcBarrierSatb = 1u;
inline constexpr std::uint32_t kAuraGcBarrierArena = 2u;
inline constexpr std::uint32_t kAuraGcBarrierCard = 4u;
// Issue #5736: AURA_GC_VERIFY arms the missed-promotion checker while marking.
inline constexpr std::uint32_t kAuraGcBarrierVerify = 8u;
extern std::atomic<std::uint32_t> g_aura_gc_barrier_flags;
extern std::atomic<std::uint32_t> g_aura_gc_card_active;
extern "C" void aura_gc_barrier_note_arena_push() noexcept;
extern "C" void aura_gc_barrier_note_arena_pop() noexcept;
// Issue #5744: process-wide remembered-set hooks for JIT/C-ABI mutators that
// cannot reach Evaluator directly (drained during sticky minor mark & remark).
extern "C" void aura_gc_card_record_hash(std::size_t hash_idx) noexcept;
extern "C" void aura_gc_card_record_val(std::int64_t raw_val) noexcept;
extern "C" void aura_gc_card_drain_hashes(std::vector<std::size_t>& out);
extern "C" void aura_gc_card_drain_vals(std::vector<std::int64_t>& out);

// Issue #5736: measurement-only force. AURA_GC_BARRIER_FORCE_SATB sets this
// and the collector's satb clear skips unsetting the bit, so a benchmark can
// time the flag-set dispatch across cycle boundaries. Never a correctness
// mode; the hot path does not read it.
extern std::atomic<bool> g_aura_gc_barrier_force_satb;

inline std::uint32_t aura_gc_barrier_load() noexcept {
    return g_aura_gc_barrier_flags.load(std::memory_order_acquire);
}

inline void aura_gc_satb_write_barrier(std::int64_t old_raw) noexcept {
    if ((aura_gc_barrier_load() & kAuraGcBarrierSatb) != 0) [[unlikely]]
        aura_gc_satb_record_slow(old_raw);
}

// Issue #5739: scheduler-cooperative incremental GC hook (yield & worker-idle slices).
// mode: 0 = fiber yield/done boundary (short micro-slice), 1 = worker idle.
// SSOT definitions live in runtime_ssot.cpp (libaura_tl_arena.so).
extern std::atomic<bool> g_aura_gc_sched_work_pending;
extern "C" void
aura_gc_set_scheduler_step_hook(bool (*fn)(int mode, std::uint64_t budget_us) noexcept) noexcept;
extern "C" void aura_gc_set_scheduler_idle_reclaim_hook(bool (*fn)() noexcept) noexcept;
extern "C" bool aura_gc_scheduler_idle_reclaim() noexcept;
extern "C" bool aura_gc_scheduler_step(int mode, std::uint64_t budget_us) noexcept;
extern "C" void aura_gc_set_scheduler_work_pending(bool pending) noexcept;
inline bool aura_gc_scheduler_work_pending() noexcept {
    return g_aura_gc_sched_work_pending.load(std::memory_order_relaxed);
}

// ── Flags ──
extern bool g_use_arena;

// ── Current-fiber-id hook (Issue #195) ──
// SSOT definition lives in runtime_ssot.cpp (compiled into
// libaura_tl_arena.so) so libaura_test_objects.so (which NEEDED-links
// libaura_tl_arena.so) resolves aura_set_current_fiber_id_fn at load
// time without depending on the JIT SOs. Same class of bug as
// g_pair_slots: when the definition lives only in aura_jit_runtime.cpp
// (JIT SOs), aura_test_objects has an undefined data symbol that
// x86_64 glibc refuses to resolve from a later-loaded DSO at load
// time (symbol lookup error, rc=127 under mold --as-needed).
using aura_fiber_id_fn_t = std::uint64_t (*)();
extern "C" void aura_set_current_fiber_id_fn(aura_fiber_id_fn_t fn);
extern "C" aura_fiber_id_fn_t aura_get_current_fiber_id_fn();

// ── AOT metrics + storm / slot C ABI (SSOT in runtime_ssot.cpp) ──
// service.ixx / evaluator.ixx / shape_profiler.cpp live in
// libaura_test_objects.so and call these at boot. x86_64 glibc will
// not resolve an undefined from a later-loaded JIT DSO at load time
// (mold --as-needed → rc=127: undefined symbol: aura_set_aot_metrics).
// Strong defs live here; JIT libs register the real impls via the
// hook setters so they interpose after their .so is loaded.
extern "C" void* aura_get_aot_metrics(void);
extern "C" void aura_ensure_aot_metrics(void* metrics);
extern "C" std::uint64_t aura_aot_metrics_lazy_init_total(void);
extern "C" std::uint64_t aura_aot_metrics_explicit_sets_total(void);

extern "C" void aura_register_storm_c_abi(std::uint8_t (*get)(void), void (*set_shape)(int));
extern "C" void aura_register_aot_slot_c_abi(std::size_t (*count_behind)(void),
                                             void (*inject)(std::int64_t),
                                             void (*clear_slot)(std::int64_t),
                                             std::size_t (*invalidate)(void*),
                                             std::uint64_t (*map_size)(void));

// ── Bridge-hook workspace write lock (Issue #1998 / B-024) ──
// The IR MakePair mirror still acquires this before push to file-scope
// g_owned_pair_slots_ so PairSlotCleanup's destructor walk cannot race
// that vector. Issue #898: aura_alloc_pair does not take this lock.
// Pair memory for that path is a thread-local slab linked once. The
// functions are trampolines into host-registered hook fns via g_lock_hooks
// (aura_jit_runtime.cpp) -- if the host hasn't registered hooks, the
// calls are no-ops (host has its own locking discipline) and the
// assertion is on the IR-executor path only.
extern "C" void aura_lock_workspace_write();
extern "C" void aura_unlock_workspace_write();

// ── FlatHashTable: contiguous hash table storage (Phase 4c) ──
// Single malloc block, layout (all offsets in bytes):
//   [0..8)       capacity   (uint64_t)
//   [8..16)      size       (uint64_t)
//   [16..16+cap) metadata   (uint8_t[capacity], 0xFF=empty)
//   [keys_offset...)       keys     (int64_t[capacity])
//   [values_offset...)     values   (int64_t[capacity])
struct FlatHashTable {
    uint64_t capacity;
    uint64_t size;
    // Data follows immediately after this struct header
    // metadata[0..capacity-1]
    // keys[0..capacity-1]
    // values[0..capacity-1]

    // Two uint64_t fields (capacity + size) = 16 bytes
    static constexpr uint64_t HEADER_SIZE = 16;

    // Issue #6126: store tombstone count as a trailing uint64_t right after
    // values[capacity] so HEADER_SIZE=16 and all JIT inline GEP offsets
    // (capacity/size/metadata/keys/values) stay completely unchanged.
    static uint64_t total_bytes(uint64_t cap) {
        return HEADER_SIZE + cap * (1 + 8 + 8) + sizeof(uint64_t);
    }

    uint8_t* metadata() { return reinterpret_cast<uint8_t*>(this) + HEADER_SIZE; }
    int64_t* keys() { return reinterpret_cast<int64_t*>(metadata() + capacity); }
    int64_t* values() { return reinterpret_cast<int64_t*>(keys() + capacity); }
    uint64_t& tombstones() { return *reinterpret_cast<uint64_t*>(values() + capacity); }

    const uint8_t* metadata() const { return const_cast<FlatHashTable*>(this)->metadata(); }
    const int64_t* keys() const { return const_cast<FlatHashTable*>(this)->keys(); }
    const int64_t* values() const { return const_cast<FlatHashTable*>(this)->values(); }
    uint64_t tombstones() const { return *reinterpret_cast<const uint64_t*>(values() + capacity); }

    static FlatHashTable* create(uint64_t cap); // runtime_ssot.cpp (libaura_tl_arena.so)
    static void destroy(FlatHashTable* ht);
    // Rehash into a NEW block of new_cap slots and return it (nullptr on
    // OOM; this table is untouched). Issue #4571: the old in-place form
    // memcpy'd the larger table over this block (heap overflow once JIT
    // hash-set! grew past capacity 8). The caller publishes the result in
    // g_hash_tables under the write lock and destroys the old block.
    FlatHashTable* rebuild(uint64_t new_cap) const; // aura_jit_runtime.cpp
};

// Issue #5519: defer frees of a superseded hash block to a safepoint.
// Issue #5518: incremented whenever a pair allocation hits the id cap.
extern "C" std::uint64_t aura_pair_capacity_exhausted_total();
extern "C" std::uint64_t aura_float_pool_capacity_exhausted_total() noexcept;
extern "C" std::uint64_t aura_jit_string_pool_capacity_exhausted_total() noexcept;
extern "C" void aura_retire_hash_table(FlatHashTable* table);
extern "C" std::size_t aura_drain_retired_hash_tables();
extern "C" std::size_t aura_retired_hash_table_count();
// Issue #5738: bounded offline (STW) evacuation of live FlatHashTable blocks
// from low-occupancy (<25%) L2 regions via the indirect g_hash_tables table.
extern "C" std::size_t aura_gc_evacuate_sparse_hash_tables(std::size_t max_objs) noexcept;

// Issue #6065: paged, non-moving hash table directory. Fixed 1024-slot chunks
// never reallocate, so per-table operations only need aura_hash_shard_mutex(hidx)
// instead of the process-global aura_hash_registry_mutex().
class HashTableStore {
public:
    class ConstIterator {
    public:
        using iterator_category = std::random_access_iterator_tag;
        using value_type = FlatHashTable*;
        using difference_type = std::ptrdiff_t;
        using pointer = FlatHashTable* const*;
        using reference = FlatHashTable*;

        ConstIterator(const HashTableStore* store, std::size_t idx) noexcept
            : store_(store)
            , idx_(idx) {}
        FlatHashTable* operator*() const noexcept { return store_->load(idx_); }
        ConstIterator& operator++() noexcept {
            ++idx_;
            return *this;
        }
        ConstIterator operator++(int) noexcept {
            auto copy = *this;
            ++idx_;
            return copy;
        }
        ConstIterator& operator--() noexcept {
            --idx_;
            return *this;
        }
        ConstIterator& operator+=(difference_type delta) noexcept {
            idx_ = static_cast<std::size_t>(static_cast<difference_type>(idx_) + delta);
            return *this;
        }
        difference_type operator-(const ConstIterator& other) const noexcept {
            return static_cast<difference_type>(idx_) - static_cast<difference_type>(other.idx_);
        }
        bool operator==(const ConstIterator& other) const noexcept { return idx_ == other.idx_; }
        bool operator!=(const ConstIterator& other) const noexcept { return idx_ != other.idx_; }
        bool operator<(const ConstIterator& other) const noexcept { return idx_ < other.idx_; }

    private:
        const HashTableStore* store_;
        std::size_t idx_;
    };

    [[nodiscard]] std::size_t size() const noexcept {
        return size_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool empty() const noexcept { return size() == 0; }
    void shrink_to_fit() noexcept {}

    [[nodiscard]] FlatHashTable* load(std::size_t idx) const noexcept;
    void store(std::size_t idx, FlatHashTable* ptr) noexcept;

    FlatHashTable*& operator[](std::size_t idx) noexcept;
    FlatHashTable* operator[](std::size_t idx) const noexcept { return load(idx); }

    void push_back(FlatHashTable* ptr);
    void clear() noexcept;

    [[nodiscard]] ConstIterator begin() const noexcept { return {this, 0}; }
    [[nodiscard]] ConstIterator end() const noexcept { return {this, size()}; }

    void set_reachable(std::size_t idx, std::uint8_t val) noexcept;
    [[nodiscard]] std::uint8_t get_reachable(std::size_t idx) const noexcept;
    void set_layout_flags(std::size_t idx, std::uint8_t flags) noexcept;
    [[nodiscard]] std::uint8_t get_layout_flags(std::size_t idx) const noexcept;
    void note_kv_layout(std::size_t idx, std::int64_t key_raw, std::int64_t val_raw) noexcept;

private:
    std::atomic<std::size_t> size_{0};
};

extern HashTableStore g_hash_tables;

// AOT table epoch SSOT (runtime_ssot.cpp). aura_jit_bridge.cpp fetch_adds
// this same object; the C getter is aura_aot_func_table_epoch().
extern std::atomic<std::uint64_t> g_aot_table_epoch;

// ── TL Arena API ──
// Returns true on success. On OOM leaves base==nullptr and returns false (no exit).
bool tl_arena_init(TLarena* arena);
void tl_arena_destroy(TLarena* arena);
void tl_arena_reset(TLarena* arena);
// Returns nullptr on OOM (no exit). Lazily inits when base is null.
void* tl_arena_alloc(TLarena* arena, size_t size, size_t align);
// Issue #3265: push/pop use TLarena::marks[] (not arena memory).
void tl_arena_push(TLarena* arena);
void tl_arena_pop(TLarena* arena);

// Issue #5518: pair id recycling for arena scopes. An arena-scoped cons
// records its id via aura_note_arena_pair; tl_arena_pop walks the recs back
// to the saved watermark and releases each id (clear cell + stamp, hand the
// id to this thread's free batch). The next push_back reuses it instead of
// growing the fixed 2^26 directory.
extern "C" void aura_note_arena_pair(std::int64_t id, PairSlot* slot);

// Issue #5518 phase 2: JIT frame accounting. Every native JIT entry bumps the
// counter and every return drops it, so the evaluator sweep can tell whether
// any unrooted JIT frame (values only in its slot allocas) is live. Overcount
// (an unwind that skips the leave) only disables reclamation; it never frees a
// live pair.
extern "C" void aura_jit_frame_enter();
extern "C" void aura_jit_frame_leave();
extern "C" void aura_pair_roots_push(const std::int64_t* slots, std::uint32_t count);
extern "C" void aura_pair_roots_pop();
// Issue #6140: JIT return-value root handle (published before frame pop).
extern "C" void aura_jit_ret_root_set(std::int64_t v);
extern "C" void aura_jit_ret_root_clear();
extern "C" std::uint32_t aura_pair_roots_depth();
extern "C" std::uint64_t aura_pair_roots_total_depth();
extern "C" std::uint32_t aura_pair_roots_overflowed();
extern "C" std::uint32_t aura_pair_roots_active_overflow();
extern "C" std::uint64_t aura_pair_roots_overflow_total();
extern "C" std::uint32_t aura_pair_roots_last_overflow_depth();
extern "C" std::uint32_t aura_pair_roots_max_overflow_depth();
extern "C" std::uint64_t aura_pair_roots_conservative_fallbacks_total();
extern "C" std::uint32_t aura_pair_gc_armed();
extern "C" std::uint64_t aura_pair_jit_base();
// Detach a stale IR-mirrored g_pair_slots entry when an evaluator pair slot is
// reclaimed, tail-trimmed, or rolled back. Leaving a non-null PairSlot* behind
// causes JIT pair reads (L2 inline + pair_field_locked) to read stale car/cdr
// after TLAB/push_back/mint_pair_run re-allocates the same slot id.
inline std::uint64_t eval_pair_jit_base_cached() noexcept {
    static const std::uint64_t kBase = aura_pair_jit_base();
    return kBase;
}
inline void detach_eval_pair_mirror(std::size_t id, std::int64_t void_val) noexcept
#if defined(__cpp_contracts)
    pre(id < eval_pair_jit_base_cached())
#endif
{
    if (id < g_pair_slots.size()) {
        if (PairSlot* slot = g_pair_slots[id]) {
            slot->car = void_val;
            slot->cdr = void_val;
            (void)g_pair_slots.release(id, slot);
        }
    }
}
inline void detach_eval_pair_mirrors_range(std::size_t begin, std::size_t end,
                                           std::int64_t void_val) noexcept
#if defined(__cpp_contracts)
    pre(begin <= end)
#endif
{
    const std::size_t limit = std::min<std::size_t>(
        end, std::min<std::size_t>(g_pair_slots.size(), eval_pair_jit_base_cached()));
    for (std::size_t id = begin; id < limit; ++id)
        detach_eval_pair_mirror(id, void_val);
}
// Issue #6131 test hook: force conservative fallback on overflow so tests can
// deterministically verify conservative full-root scanning and unwind recovery.
extern "C" std::uint32_t aura_pair_roots_set_force_conservative_for_test(std::uint32_t enable);
std::uint64_t aura_jit_frames_active();
// Issue #6338 / #6330: zero-overhead quiescent drain hook for retired JIT
// executable code pages. Invoked when g_jit_frames_active drops to 0 and
// retired code is pending, or from idle GC reclaim.
using AuraJitQuiescentDrainFn = void (*)() noexcept;
void aura_jit_register_quiescent_drain(AuraJitQuiescentDrainFn fn) noexcept;
void aura_jit_note_retired_added(std::size_t count) noexcept;
void aura_jit_note_retired_drained(std::size_t count) noexcept;
void aura_jit_drain_retired_code_if_quiescent() noexcept;
bool aura_jit_code_quiescent() noexcept;
void aura_jit_host_code_enter() noexcept;
void aura_jit_host_code_leave() noexcept;
void* aura_jit_host_code_pin() noexcept;
void aura_jit_host_code_unpin(void* pin) noexcept;
// Pins retired code from before host lookup until after the native function
// has returned to its host caller. The generated epilogue runs too early to
// provide either guarantee.
class AuraJitHostCodeGuard {
public:
    AuraJitHostCodeGuard() noexcept
        : pin_(aura_jit_host_code_pin()) {}
    ~AuraJitHostCodeGuard() { aura_jit_host_code_unpin(pin_); }
    AuraJitHostCodeGuard(const AuraJitHostCodeGuard&) = delete;
    AuraJitHostCodeGuard& operator=(const AuraJitHostCodeGuard&) = delete;
    AuraJitHostCodeGuard(AuraJitHostCodeGuard&&) = delete;
    AuraJitHostCodeGuard& operator=(AuraJitHostCodeGuard&&) = delete;

private:
    void* pin_;
};

// Slot free list for reclaimed JIT heap pairs (thread-local: a slot freed by
// the sweep is reused by the same thread's next cons).
extern "C" void aura_pair_slot_free(PairSlot* slot);
extern "C" PairSlot* aura_pair_slot_take();
extern "C" std::size_t aura_pair_slab_scavenge_slots(PairSlot** slots, std::size_t count);
extern "C" void aura_pair_slot_pool_scavenge();
extern "C" void aura_pair_scavenge_jit_segments(std::uint64_t highest_live_jit_id);
extern "C" std::uint64_t aura_pair_scavenge_jit_prepare(std::uint64_t highest_live_jit_id);
extern "C" void aura_pair_scavenge_jit_segment(std::size_t s);
extern "C" void aura_pair_jit_segment_range(std::uint64_t old_jw, std::size_t* begin,
                                            std::size_t* end);
extern "C" void aura_pair_id_recycle(std::uint64_t id);
std::uint64_t aura_pair_id_take_recycled();
extern "C" void aura_pair_scope_release_to(TLarena* arena, TLarena::PairIdRec* stop);

// Issue #1359 probes
extern "C" size_t aura_tl_arena_default_capacity();
extern "C" std::uint64_t aura_tl_arena_oom_total();

// Issue #1361: per-closure free + ID reuse
extern "C" void aura_free_closure(std::int64_t closure_id);
// Issue #4036: isolation-checked free. Production face (sandbox_mode != 0,
// i.e. Restricted/Strict, not Off) refuses a foreign-tenant-stamped slot
// (IsolationDeny, zero free) and a legacy unstamped slot (tenant 0) under
// Strict / multi-tenant. Returns 0 on free, nonzero deny code otherwise.
// Legacy aura_free_closure keeps no-check semantics (caller_tenant=0,
// sandbox_mode=0) for internal sweeps / JIT internals.
extern "C" int aura_free_closure_checked(std::int64_t closure_id, std::uint64_t caller_tenant,
                                         int sandbox_mode);
extern "C" std::int64_t aura_alloc_closure(std::int64_t func_id);
extern "C" std::int64_t aura_alloc_closure_arena(std::int64_t func_id);
// Issue #4036: explicit-tenant alloc seam (same stamp point as
// aura_alloc_closure) for test/tooling links where the strong owner hook is
// shadowed by the light-link weak stub.
extern "C" std::int64_t aura_alloc_closure_tenant(std::int64_t func_id, std::uint64_t owner_tenant);
extern "C" void aura_closure_set_name(std::int64_t closure_id, const char* name);
extern "C" void aura_closure_capture(std::int64_t closure_id, std::int64_t idx, std::int64_t val);
// Issue #4094: explicit-context capture seam (#4036 aura_free_closure_checked
// shape — light-link test binaries shadow the strong owner hooks with weak
// fail-closed stubs, so tests drive caller/face explicitly). Same gated
// write body as the production ABI: a foreign-stamped slot refuses the
// capture, a legacy unstamped (0) slot fails closed under Strict /
// multi-tenant, and the deny routes through check_workspace_isolation
// (IsolationDeny, zero store). Soft/Off (mode 0) keeps today's store.
extern "C" void aura_closure_capture_checked(std::int64_t closure_id, std::int64_t idx,
                                             std::int64_t val, std::uint64_t caller_tenant,
                                             int sandbox_mode);
// Issue #4094: value-observation read for the capture ACs (unisolated
// diagnostic family of aura_closure_get_env_gen; not a JIT surface).
extern "C" std::int64_t aura_closure_env_get(std::int64_t closure_id, std::int64_t idx);
extern "C" std::int64_t aura_closure_call(std::int64_t closure_id, std::int64_t* args,
                                          std::int64_t argc);
// Issue #3635: blessed anon closure native-dispatch entry — sole legal
// call-time transaction owner (fresh-check + MustDeopt + deopt_pending +
// #2472 TOCTOU). New dispatch surfaces route here; direct closure-table
// reads / native fn-ptr invocation outside the table TU fail
// scripts/coverage_closure_dispatch_entry.py (per-line
// "#3635-allow-direct" annotation opt-out).
extern "C" std::int64_t aura_closure_dispatch_native_checked(std::int64_t closure_id,
                                                             std::int64_t* args, std::int64_t argc);
// Issue #3948: C ABI wrapper of production_apply_closure_densify_hard_refuse
// (window → LCP → remap). Native prologue consults this — same densify
// stale gate as TW apply_closure. Soft/Off: helper returns 0 after the
// production_defaults load (no window/remap). eval_id may be null
// (process-wide LCP fallback).
extern "C" int aura_production_densify_stale_refuse(void* eval_id) noexcept;
// Issue #3946: native dispatch notes a TemporaryMovingLivePtrCanary token
// so auto-arm / RegionExclusive Moving soft-gates while native is live
// (same #3857 inventory). Soft / !Moving: note is a no-op.
extern "C" void aura_note_temporary_moving_live_ptr(void* p) noexcept;
extern "C" void aura_unnote_temporary_moving_live_ptr(void* p) noexcept;
// Issue #2013 / #2092 / #2128: after successful reemit, retarget live
// closures whose stable_func_id (NOT display name — name is unstable
// under redefine / gensym / multi-define) is in the reemit set: rewrite
// func_id + restamp bridge_epoch under the closure table write lock.
// Returns remapped closure count. stable_ids length n; new_bridge_epoch
// is post-commit table epoch. Legacy name fallback (off by default,
// gated by aura_set_remap_name_fallback_enabled()) bumps
// live_closure_remap_name_fallback_total when used.
// Issue #2128: reemit candidates that cannot be remapped get
// MustDeoptBeforeNextCall; aura_closure_call force-deopts before native.
extern "C" std::uint64_t aura_remap_live_closures_after_reemit(const std::uint32_t* stable_ids,
                                                               std::size_t n,
                                                               std::uint64_t new_bridge_epoch);
// Issue #2602: synchronous remount walk for named live closures
// (stable_func_id != 0) on reemit success. Closes the MustDeopt
// window between reemit and first call. Bumps
// live_closure_sync_remount_ok_total / _fail_total (distinct from
// call-time closure_capture_remount_*). Anonymous (sid=0) stay on
// the existing call-time path. Zero extra work when no live named
// closures. out params may be null.
extern "C" void aura_sync_remount_named_live_closures(std::uint64_t* ok_count,
                                                      std::uint64_t* fail_count);
// Issue #2637: anonymous / residual (sid == 0) sync remount walk on
// reemit. Mirrors the named path (#2602) on the opposite sid branch.
// Out params may be null. Zero extra work when env AURA_SYNC_REMOUNT_ANON
// is unset (default off, per AC1) OR no live anonymous closures
// (nslots==0 short-circuit). Bumps
// live_closure_sync_remount_anon_ok_total / _fail_total (distinct from
// the named sync counters; no double-counting because named / anon
// paths filter on the opposite sid).
extern "C" void aura_sync_remount_anon_live_closures(std::uint64_t* ok_count,
                                                     std::uint64_t* fail_count);
// Issue #2691: captured-only anon (sid==0 && has env/linear) sync remount
// on reemit. Distinct counters from full anon walk (#2637). Soft zero-cost
// when no captures match. Out params may be null.
extern "C" void aura_sync_remount_anon_captured_live_closures(std::uint64_t* ok_count,
                                                              std::uint64_t* fail_count);
// Issue #2850: bounded pure-anon (sid==0 && !env/linear) sync remount
// on reemit success. Budget from aura_sync_remount_pure_anon_budget_default
// (default 64 under production; 0 Soft). Out params may be null.
extern "C" std::uint64_t aura_sync_remount_pure_anon_budget_default();
extern "C" void aura_sync_remount_pure_anon_live_closures(std::uint64_t budget,
                                                          std::uint64_t* ok_count,
                                                          std::uint64_t* skip_budget_count);
// Issue #2893: adaptive pure-anon budget + pressure signal (refine #2850).
// budget_default becomes adaptive when env AURA_SYNC_REMOUNT_PURE_ANON_BUDGET
// is unset (production base 64 scaled by pressure to ceiling 256); env exact
// value still forces fixed. budget_base returns the fixed base (used by the
// bridge to shrink under storm throttle). note_walk_outcome feeds skip
// pressure after each walk; observe_deopt_window adds read-only
// HotUpdateRegistry deopt-window pressure. budget_current / pressure_bp are
// the query-surface signals (0-10000 bp).
extern "C" std::uint64_t aura_sync_remount_pure_anon_budget_base() noexcept;
extern "C" void aura_pure_anon_note_walk_outcome(std::uint64_t ok, std::uint64_t skip) noexcept;
extern "C" void aura_pure_anon_observe_deopt_window(std::uint64_t deopt_window_count) noexcept;
extern "C" std::uint64_t aura_sync_remount_pure_anon_budget_current() noexcept;
extern "C" std::uint64_t aura_pure_anon_pressure_bp() noexcept;
// Issue #2950: pure-anon pressure-driven background remount queue.
// Enqueue on budget-exhausted pure-anon slots during reemit-success walk;
// drain on BoundaryExit / reemit pipeline amortized path (never steal
// #2715). Cap = 256 (budget ceiling). Soft / budget=0 → no enqueue.
extern "C" void aura_pure_anon_bg_enqueue(std::int64_t closure_id) noexcept;
extern "C" void aura_pure_anon_bg_remount_drain(std::uint64_t max_n) noexcept;
extern "C" std::uint64_t aura_pure_anon_bg_pending() noexcept;
extern "C" std::uint64_t aura_pure_anon_bg_enqueue_total_v_read() noexcept;
extern "C" std::uint64_t aura_pure_anon_bg_drain_ok_total_v_read() noexcept;
extern "C" std::uint64_t aura_pure_anon_bg_drain_fail_total_v_read() noexcept;
extern "C" std::uint64_t aura_pure_anon_bg_overflow_total_v_read() noexcept;
// Issue #3024: production overflow MustDeopt (additive).
extern "C" std::uint64_t aura_pure_anon_bg_overflow_must_deopt_total_v_read() noexcept;
extern "C" void aura_test_reset_pure_anon_bg_queue() noexcept;
// Issue #3342: production heal amortize when success BoundaryExit is absent.
// Soft / budget=0: no-op. Never steal-complete (#2715).
extern "C" void aura_pure_anon_maybe_heal_starved(void) noexcept;
// Issue #2928: budgeted residual live-closure remount (round-robin cursor +
// budget B, default 32 production / 0 Soft). Outside reemit-success paths
// (#2602/#2691/#2850). budget_skip under hard storm / reemit throttle.
// Soft / budget=0 / nslots==0 → zero walk beyond one budget load.
// Issue #2977: production prefers sid-bit ∩ (force_jit | last_success)
// inside the same budget; Soft / mask idle unchanged.
extern "C" std::uint64_t aura_residual_remount_budget_default() noexcept;
extern "C" std::uint64_t aura_residual_remount_cursor() noexcept;
extern "C" std::uint64_t aura_residual_remount_ok_total_v_read() noexcept;
extern "C" std::uint64_t aura_residual_remount_budget_skip_total_v_read() noexcept;
extern "C" std::uint64_t aura_residual_remount_prefer_force_jit_total_v_read() noexcept;
extern "C" std::uint64_t aura_residual_remount_prefer_hit_total_v_read() noexcept;
extern "C" void aura_residual_live_closure_remount_tick(std::uint64_t budget);
// Issue #3886: coalesce pipeline + BoundaryExit residual remount.
// Issue #4024: exit gen keyed per Evaluator (peer BoundaryExit no steal).
extern "C" int aura_residual_remount_tick_coalesce(std::uint64_t budget);
extern "C" void aura_residual_remount_note_boundary_exit();
// Issue #4025: quiet residual remount nudge after heal clears define-active.
extern "C" void aura_residual_remount_quiet_nudge() noexcept;
extern "C" int aura_residual_remount_quiet_nudge_pending() noexcept;
extern "C" void aura_test_set_residual_remount_budget(std::uint64_t budget) noexcept;
extern "C" void aura_test_set_residual_remount_cursor(std::uint64_t cursor) noexcept;
extern "C" void aura_test_set_closure_stable_func_id(std::int64_t closure_id,
                                                     std::uint32_t sid) noexcept;
// Issue #3746: inject unstamped table epoch (alloc stamps current).
extern "C" void aura_test_set_closure_table_epoch(std::int64_t closure_id,
                                                  std::uint64_t epoch) noexcept;
extern "C" void aura_test_set_residual_remount_force_skip(int v) noexcept;
extern "C" void aura_test_reset_residual_remount_state() noexcept;
// Issue #2978: reemit-success sync remount of named closures the
// #3229 define side set covers. last_reemit_success is a #3445
// reason-group gate (mask != 0), not a sid bitmap. Cap default 64
// production / 0 Soft. Overflow falls through to residual. Soft /
// mask==0 / cap==0 / define-idle (#3976) → zero walk.
extern "C" std::uint64_t aura_reemit_success_sync_covered_cap_default() noexcept;
extern "C" std::uint64_t aura_reemit_success_sync_covered_ok_total_v_read() noexcept;
extern "C" std::uint64_t aura_reemit_success_sync_covered_fail_total_v_read() noexcept;
extern "C" std::uint64_t aura_reemit_success_sync_covered_cap_hit_total_v_read() noexcept;
extern "C" std::uint64_t aura_reemit_success_sync_covered_budget_skip_total_v_read() noexcept;
extern "C" void aura_note_reemit_success_sync_covered_budget_skip() noexcept;
extern "C" void aura_sync_remount_covered_named_live_closures(std::uint64_t mask,
                                                              std::uint64_t cap);
extern "C" void aura_test_set_reemit_success_sync_covered_cap(std::uint64_t cap) noexcept;
extern "C" void aura_test_reset_reemit_success_sync_covered_state() noexcept;
// Issue #2128: test / host hooks for MustDeoptBeforeNextCall flag.
extern "C" void aura_closure_set_must_deopt(std::int64_t closure_id, int v);
extern "C" int aura_closure_get_must_deopt(std::int64_t closure_id);
// Issue #3247: sticky observe (does **not** clear). Agent must not treat
// this as consume. Clear is remount success / remap / alloc /
// aura_closure_call force-deopt (exclusive + #2472).
extern "C" int aura_get_closure_must_deopt_before_next_call(std::int64_t closure_id);

// Issue #2092: legacy name-fallback toggle. Off by default (AC3) —
// wired hosts opt in only when they want pre-#2092 behavior for
// legacy closures (stored stable_func_id == 0). Production impl in
// aura_jit_runtime.cpp; weak stub in aura_jit_bridge_stub.cpp so
// light test binaries link cleanly without the production TU.
extern "C" void aura_set_remap_name_fallback_enabled(int v);
extern "C" int aura_get_remap_name_fallback_enabled(void);
// Issue #2017: clear g_closure_cache entries for one cid (proactive after
// compact-env-frames remap so the next call does not hit a stale generation).
extern "C" void aura_invalidate_closure_cache_for(std::int64_t closure_id);
// Issue #2042: bulk-clear PrimCall / JIT g_closure_cache after invalidate
// so hot apply cannot hit a stale native entry for expired live closures.
extern "C" void aura_invalidate_all_closure_caches(void);
// Issue #2043: process-global linear-ownership epoch (dual-write from
// Evaluator::bump_linear_ownership_epoch under mutate finalize window).
// JIT linear_epoch_safety_check / apply dual-path consult this.
extern "C" void aura_set_linear_ownership_epoch(std::uint64_t v);
extern "C" std::uint64_t aura_get_linear_ownership_epoch(void);
// Issue #2017: module-safe C entry for HotUpdateRegistry::notify_epoch_bump
// (module partitions cannot attach the C++ registry — #1956 link discipline).
extern "C" void aura_hot_update_notify_epoch_bump(std::uint64_t epoch);
extern "C" std::uint64_t aura_closure_free_total();
extern "C" std::uint64_t aura_closure_reuse_total();
extern "C" std::size_t aura_closure_live_count();
extern "C" std::size_t aura_closure_slot_count();
extern "C" int aura_closure_is_freed(std::int64_t closure_id);
// Issue #1890: times multi-vector desync was detected and capture/free refused
// or continued with a soft fail (process-wide, release-safe).
extern "C" std::uint64_t aura_closure_table_vector_desync_prevented_total(void);
// Issue #1706: 1 if closure_id indexes an allocated table slot
// (may still be freed — use aura_closure_is_freed for live-call gate).
// Disambiguates provenance accessors that return 0 for both OOR and epoch 0.
extern "C" int aura_closure_exists(std::int64_t closure_id);
// Issue #1707: count of closure-cache generation mismatches (torn-read prevented).
extern "C" std::uint64_t aura_closure_cache_generation_mismatch_total(void);
// Issue #1710: unchecked pair car/cdr fallbacks (OOB or defuse drift).
extern "C" std::uint64_t aura_unchecked_pair_fallback_total(void);
extern "C" void aura_pair_l2_stamp_defuse(std::uint64_t version);
extern "C" void aura_pair_l2_clear_defuse_stamp(void);
extern "C" std::int64_t aura_pair_car_unchecked(std::int64_t pair_val);
extern "C" std::int64_t aura_pair_cdr_unchecked(std::int64_t pair_val);
extern "C" std::int64_t aura_pair_car(std::int64_t pair_val);
extern "C" std::int64_t aura_pair_cdr(std::int64_t pair_val);
extern "C" std::int64_t aura_alloc_pair(std::int64_t car, std::int64_t cdr);

// ── JIT / runtime C ABI (defined in aura_jit_runtime.cpp, aura_jit_bridge.cpp) ──
extern "C" std::int64_t aura_jit_test();
// Issue #4093: JIT cell / hash C ABI (tenant-gated under the production
// face; the stamps live in g_cell_tenants / g_hash_tenants).
extern "C" std::int64_t aura_new_cell(void);
extern "C" std::int64_t aura_new_cell_tenant(std::int64_t owner_tenant);
extern "C" std::int64_t aura_cell_get(std::int64_t cell_id);
extern "C" void aura_cell_set(std::int64_t cell_id, std::int64_t val);
extern "C" std::int64_t aura_hash_ref(std::int64_t hash_val, std::int64_t key_val);
// Issue #4855: the JIT's inline hash-ref answers a missing key with the void
// sentinel; the hash-ref primitive RAISES an error naming the key. The
// evaluator wires a hook that mints the same error value so the eval, IR and
// JIT faces agree. Unwired (AOT / light-link) keeps the void sentinel.
extern "C" void aura_set_jit_hash_miss_error(std::int64_t (*hook)(void*, std::int64_t), void* user);
extern "C" std::int64_t aura_hash_ref_miss_error(std::int64_t key_val);
// Issue #5558: JIT fixnum + - * overflow mints the interpreter's error value.
extern "C" void aura_set_jit_fixnum_overflow(std::int64_t (*hook)(void*), void* user);
extern "C" std::int64_t aura_fixnum_overflow_error(void);
// Issue #5933: a failed CastOp (typed boundary / explicit cast) mints the
// interpreter's TypeError value. `type_tag` is the base tag (0=Int,
// 1=String, 2=Bool, 4=Float), `blame` is line<<16|col or 0.
extern "C" void aura_set_jit_cast_error(std::int64_t (*hook)(void*, std::int64_t, std::int64_t,
                                                             std::int64_t),
                                        void* user);
extern "C" std::int64_t aura_cast_boundary_error(std::int64_t type_tag, std::int64_t blame,
                                                 std::int64_t value);
// Issue #5940: a non-numeric JIT arithmetic operand mints the interpreter's
// TypeError value with the operation, argument index, expected/got types and
// value. op: 0=+, 1=-, 2=*, 3=/.
extern "C" void aura_set_jit_arith_error(std::int64_t (*hook)(void*, std::int64_t, std::int64_t,
                                                              std::int64_t, std::int64_t),
                                         void* user);
extern "C" std::int64_t aura_jit_arith_type_error(std::int64_t op_kind, std::int64_t lhs,
                                                  std::int64_t rhs, std::int64_t blame);
// Issue #5558: IR catch binds the cause string (Local operands[2]==1).
// The host JIT calls this so display prints that string. Unwired returns
// the value unchanged. A cause string is re-interned into the JIT pool.
extern "C" void aura_set_jit_error_cause(std::int64_t (*hook)(void*, std::int64_t), void* user);
extern "C" std::int64_t aura_jit_error_cause(std::int64_t val);
extern "C" std::int64_t aura_hash_set(std::int64_t hash_val, std::int64_t pair_val);
extern "C" std::int64_t aura_hash_remove(std::int64_t hash_val, std::int64_t key_val);
// Issue #4093: owner production-face + isolation hooks (same wiring class
// as aura_jit_owner_require_effect; strong defs in service.ixx, weak
// stubs in aura_jit_prim_dispatch_stub.cpp).
extern "C" int aura_jit_owner_sandbox_mode(void) noexcept;
extern "C" int aura_jit_owner_check_isolation(std::uint64_t target_tenant, std::uint64_t ref_tenant,
                                              std::uint16_t bits, const char* op) noexcept;
// Issue #3720: owner Mutate choke for the JIT hash/cell C ABI (strong def
// in service.ixx, weak fail-closed stub in aura_jit_prim_dispatch_stub.cpp;
// unwired owner → 0 = deny, no silent write).
extern "C" int aura_jit_owner_require_effect(std::uint16_t bits, const char* op) noexcept;
// Issue #4093: explicit-context checked seams (#4036 aura_free_closure_checked
// shape) — light-link test binaries shadow the strong owner hooks with weak
// fail-closed stubs, so tests drive the gate with explicit caller/face. Same
// bodies the production ABI runs; not a second capability model.
extern "C" std::int64_t aura_cell_get_checked(std::int64_t cell_id, std::uint64_t caller_tenant,
                                              int sandbox_mode);
extern "C" void aura_cell_set_checked(std::int64_t cell_id, std::int64_t val,
                                      std::uint64_t caller_tenant, int sandbox_mode);
extern "C" std::int64_t aura_hash_ref_checked(std::int64_t hash_val, std::int64_t key_val,
                                              std::uint64_t caller_tenant, int sandbox_mode);
// Issue #6070 follow-up: probe the JIT-layout (splitmix64 + 0x80) chain for
// the primitive-dispatch bridge (hash-ref / hash-has-key?) before falling back
// to the evaluator primitive (which probes the FNV/fingerprint layout).
// Returns 1 and writes *out_val on hit; 0 on miss / deny / non-hash.
extern "C" int aura_hash_lookup_jit_layout(std::int64_t hash_val, std::int64_t key_val,
                                           const char* op, std::int64_t* out_val);
// Issue #4693: OpHashRef's table fetch. The one-arg symbol is the IR call.
// The checked twin is that body with an explicit caller and face (light-link
// owner hooks are the weak stubs). A non-RefHash operand returns null before
// the index shift. Armed and foreign returns null. Not a second gate model.
extern "C" const FlatHashTable* aura_hash_get_flat_table_checked(std::int64_t hash_val,
                                                                 std::uint64_t caller_tenant,
                                                                 int sandbox_mode);
extern "C" const FlatHashTable* aura_hash_get_flat_table(std::int64_t hash_val);
// Issue #6331: unified JIT/interpreter hash shard-lock helpers.
// Canonical lock order: workspace_mtx_ -> aura_hash_registry_mutex() ->
// aura_hash_shard_mutex(hidx).
extern "C" const FlatHashTable* aura_hash_get_flat_table_locked(std::int64_t hash_val);
extern "C" void aura_hash_shard_lock(std::int64_t hash_val) noexcept;
extern "C" void aura_hash_shard_unlock(std::int64_t hash_val) noexcept;
extern "C" std::int64_t aura_hash_set_checked(std::int64_t hash_val, std::int64_t pair_val,
                                              std::uint64_t caller_tenant, int sandbox_mode);
// Issue #4110: armed-face owner compare for the evaluator tree-walker hash
// primitives (hash-ref / hash-has-key? / hash-set! / hash-remove! in
// evaluator_primitives_vector.cpp) — the same jit_tenant_gate_armed +
// jit_tenant_gate compare aura_hash_ref_checked runs before its probe,
// exported because the gate helpers are TU-static to aura_jit_runtime.cpp.
// Returns true when the access must be SKIPPED (armed + stamp mismatch; the
// deny fires through check_workspace_isolation). Unarmed (Soft/Off/
// single-tenant): returns false and never loads g_hash_tenants — the face
// probe precedes any stamp read (the zero-cost contract). Tests drive
// caller/face explicitly (#4036 light-link rationale).
extern "C" bool aura_hash_gate_checked(std::uint64_t hidx, std::uint64_t caller_tenant,
                                       int sandbox_mode, const char* op);
extern "C" std::int64_t aura_pair_car_unchecked_checked(std::int64_t pair_val,
                                                        std::uint64_t caller_tenant,
                                                        int sandbox_mode);
// Issue #4441: slow-path and non-L2 car/cdr (aura_pair_car / aura_pair_cdr)
// share pair_field_locked. Light-link tests pass caller and face explicitly.
extern "C" std::int64_t aura_pair_car_checked(std::int64_t pair_val, std::uint64_t caller_tenant,
                                              int sandbox_mode);
extern "C" std::int64_t aura_pair_cdr_checked(std::int64_t pair_val, std::uint64_t caller_tenant,
                                              int sandbox_mode);
// Issue #4093: alloc-time stamp seams (the C-ABI alloc shapes; explicit
// tenant per #4036 — light-link binaries cannot read the strong hook).
extern "C" std::int64_t aura_hash_alloc_tenant(std::int64_t owner_tenant);
extern "C" std::int64_t aura_alloc_pair_tenant(std::int64_t car, std::int64_t cdr,
                                               std::int64_t owner_tenant);
extern "C" const char* aura_jit_string_content(std::int64_t val);
extern "C" void aura_set_prim_dispatcher(std::int64_t (*fn)(std::int64_t, std::int64_t*,
                                                            std::int32_t));
extern "C" void aura_set_lock_hooks(void (*lock_read)(void*), void (*unlock_read)(void*),
                                    void (*lock_write)(void*), void (*unlock_write)(void*),
                                    std::uint64_t (*get_version)(void*),
                                    void (*yield_boundary)(void*), void* user_data);
// Drop process-wide lock + top-cell hooks when they still point at `user`
// (dying Evaluator). Nested CompilerService ctor overwrites the table;
// without this, ~inner leaves lock_write on a destroyed mutex.
// Strong def lives in runtime_ssot.cpp (libaura_tl_arena.so) and dispatches
// to a JIT-registered clearer (null = no-op when JIT SOs are not loaded).
extern "C" void aura_clear_evaluator_runtime_hooks(void* user);
extern "C" void aura_register_evaluator_runtime_hook_clearer(void (*fn)(void*));
// Issue #272 Cycle 5: TopCellLoad bridge to evaluator_.cells().
extern "C" void aura_set_top_cell_getter(int64_t (*fn)(void*, int64_t), void* user_data);
extern "C" void aura_clear_top_cell_getter_if_user(void* user);
// Issue #6181: TopCellStore bridge + TW closure call bridge for Tier-1.
extern "C" void aura_set_top_cell_setter(int64_t (*fn)(void*, int64_t, int64_t), void* user_data);
extern "C" void aura_clear_top_cell_setter_if_user(void* user);
extern "C" void aura_top_cell_store(int64_t cell_index, int64_t value);
// Issue #4321: JIT ConstString operands[2]==1. intern writes a
// keyword EvalValue; name reads keyword_table_[idx] for display.
extern "C" void aura_set_keyword_hooks(int64_t (*intern)(void*, const char*),
                                       const char* (*name)(void*, int64_t), void* user_data);
extern "C" void aura_clear_keyword_hooks_if_user(void* user);
// Issue #4727: JIT ConstString operands[2]==2 (quoted symbol atom). intern
// writes a symbol EvalValue through Evaluator::intern_symbol; name reads the
// interned text for display/write. Same shape as the keyword hooks because
// the JIT SO must not link the evaluator's table directly.
extern "C" void aura_set_symbol_hooks(int64_t (*intern)(void*, const char*),
                                      const char* (*name)(void*, int64_t), void* user_data);
extern "C" void aura_clear_symbol_hooks_if_user(void* user);

// Issue #452: AOT bridge metrics pointer (aot_stale_reject_count_,
// aot_region_mismatch_, aot_hot_update_success_). Defined in
// runtime_ssot.cpp (libaura_tl_arena.so) so test_objects resolves
// it at load time; exposed as C linkage so the service layer can
// bind it at startup.
namespace aura::compiler {
struct CompilerMetrics;
}
extern "C" void aura_set_aot_metrics(aura::compiler::CompilerMetrics* m);
// Issue #3177 follow-up (ASAN stack-use-after-scope): clear
// g_aot_metrics iff it currently points to `metrics`. See
// runtime_ssot.cpp / evaluator_ctor.cpp ~Evaluator for the
// destruction-order rationale.
extern "C" void aura_clear_aot_metrics_for_eval(void* metrics);
extern "C" std::int64_t aura_top_cell_get(std::int64_t cell_index);
// Issue #1493: hold-time adaptive GC safepoint frequency (fiber.cpp).
extern "C" std::uint32_t aura_gc_frequency_tune_ratio_load(void);
extern "C" void aura_gc_frequency_tune_ratio_store(std::uint32_t v);
extern "C" std::size_t aura_jit_pool_size();
extern "C" const char* aura_jit_pool_string(std::size_t idx);

// Issue #195: per-fiber exception state API (aura_jit_runtime.cpp).
extern "C" std::uint64_t aura_exception_depth();
extern "C" std::uint64_t aura_exception_fiber_count();
extern "C" void aura_exception_clear_all();
