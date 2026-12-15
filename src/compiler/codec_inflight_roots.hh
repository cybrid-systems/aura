// Issue #5294: GC roots for a payload codec's in-flight values.
//
// The channel codec rebuilds a hash / list / vector from the sender's byte
// string in a C++ frame: (hash) mints a table, each 'S' mints a string,
// each 'L'/'V' cons mints a pair. Between that mint and the moment the value
// is attached to its parent, the only reference is a local EvalValue in the
// decode lambda. The reclaims walk the VM's roots, so a mark proved the new
// table unreachable, freed it, and the caller's hash-ref / hash-keys then
// saw an empty or reused table. The same window corrupts a list under
// construction (car: not a pair, endless nesting).
//
// The registry is process-global, not thread-local: the channel handoff runs
// the sender and the receiver on different scheduler bodies, and the mark
// that frees the receiver's table can run on the sender's thread (fiber
// body exit) while the receiver is still filling it. A thread-local stack
// therefore never saw the root that mattered. Each decode registers one
// frame; every value it creates is added to that frame's list until the
// top-level decode returns. Both reclaims consult collect().
//
// This is the same provider shape as fiber_result_roots.hh (#4710) and
// ir_inflight_roots.hh (#4617): a module import cannot express the
// dependency, so a header carried by both sides states it.
#ifndef AURA_COMPILER_CODEC_INFLIGHT_ROOTS_HH_
#define AURA_COMPILER_CODEC_INFLIGHT_ROOTS_HH_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <unordered_map>
#include <vector>

namespace aura::compiler::codec_inflight_roots {

namespace detail {

    // Function-local statics keep the registry alive across translation-unit
    // initialization order (the reclaims can run before any TU's dynamic init).
    // Recursive: a CreationGuard holds it across a mint and the push that
    // publishes the minted value, and push()/publish_result() re-enter it.
    inline std::recursive_mutex& registry_mutex() {
        // Leaked on purpose: thread-local teardown can run after static
        // destructors at process exit and still needs this lock.
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
        static auto* mutex = new std::recursive_mutex();
        return *mutex;
    }

    inline std::map<std::uint64_t, std::vector<std::int64_t>>& frames() {
        static std::map<std::uint64_t, std::vector<std::int64_t>> frame_map;
        return frame_map;
    }

    inline std::atomic<std::uint64_t>& next_frame_id() {
        static std::atomic<std::uint64_t> counter{1};
        return counter;
    }

    // Issue #5928: every frame keeps the process-wide "a decode is in
    // flight" count, but only frames that do NOT publish each minted value
    // immediately (an (eval ...) FlatAST, an aura_ext call that batches its
    // roots) set the stand-down count. A registered codec frame is safe for
    // a mark that collects the registry under the same mutex as its size
    // snapshot, so it must not starve the whole process's collector.
    inline std::atomic<std::uint32_t>& active_count() {
        static std::atomic<std::uint32_t> counter{0};
        return counter;
    }

    inline std::atomic<std::uint32_t>& standdown_count() {
        static std::atomic<std::uint32_t> counter{0};
        return counter;
    }

    // The "just handed back" payload used to be ONE process-wide vector.
    // Another fiber's channel call cleared and replaced it while this
    // fiber was still between the decode return and the interpreter storing
    // the value, so a concurrent sweep reclaimed the payload
    // (bad=2 / SIGSEGV in StructuralEqual under 16 concurrent fibers).
    // Each thread now owns its pending slot, registered so every collector
    // sees all of them.
    //
    // Issue #5294: hash slots the last published payload still names. A release
    // must not free a table the caller can still reach through a payload it just
    // received, even when the mark's pair walk did not reach it.
    //
    // Issue #5928: this used to be a fixed 1 << 20 atomic array; a slot minted
    // at index >= that bound was silently reported unprotected, so a long-lived
    // process could free a table a payload just delivered. It is growable now.
    // Each publish replaces only the calling thread's set; a refcount map
    // keeps the union across live threads so another fiber's publish cannot
    // drop this fiber's protection.
    inline std::shared_mutex& protected_mutex() {
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
        static auto* mutex = new std::shared_mutex();
        return *mutex;
    }

    inline std::unordered_map<std::uint64_t, std::uint32_t>& protected_counts() {
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
        static auto* counts = new std::unordered_map<std::uint64_t, std::uint32_t>();
        return *counts;
    }

    inline std::map<std::uint64_t, std::vector<std::uint64_t>>& frame_hash_slots() {
        static std::map<std::uint64_t, std::vector<std::uint64_t>> slots;
        return slots;
    }

    inline std::atomic<std::uint64_t>& next_pending_id() {
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
        static auto* counter = new std::atomic<std::uint64_t>(1);
        return *counter;
    }

    inline std::map<std::uint64_t, void*>& pending_slots() {
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
        static auto* slots = new std::map<std::uint64_t, void*>();
        return *slots;
    }

} // namespace detail

// One pending-result slot per thread. The slot is visible to
// collect() through pending_slots(), and its destructor removes it so an
// exited fiber thread does not retain its last payload forever.
class PendingSlot {
public:
    PendingSlot() {
        slot_id_ = detail::next_pending_id().fetch_add(1, std::memory_order_relaxed);
        const std::scoped_lock lock(detail::registry_mutex());
        detail::pending_slots().emplace(slot_id_, this);
    }
    ~PendingSlot() {
        {
            const std::scoped_lock lock(detail::registry_mutex());
            detail::pending_slots().erase(slot_id_);
        }
        if (!committed_slots_.empty()) {
            const std::unique_lock<std::shared_mutex> lock(detail::protected_mutex());
            auto& counts = detail::protected_counts();
            for (const auto hidx : committed_slots_) {
                if (const auto count_it = counts.find(hidx); count_it != counts.end()) {
                    if (--count_it->second == 0)
                        counts.erase(count_it);
                }
            }
        }
    }
    PendingSlot(const PendingSlot&) = delete;
    PendingSlot& operator=(const PendingSlot&) = delete;
    PendingSlot(PendingSlot&&) = delete;
    PendingSlot& operator=(PendingSlot&&) = delete;

    [[nodiscard]] std::vector<std::int64_t>& values() noexcept { return values_; }
    [[nodiscard]] const std::vector<std::int64_t>& values() const noexcept { return values_; }
    [[nodiscard]] std::vector<std::uint64_t>& committed_slots() noexcept {
        return committed_slots_;
    }

private:
    std::uint64_t slot_id_ = 0;
    std::vector<std::int64_t> values_;
    std::vector<std::uint64_t> committed_slots_;
};

inline PendingSlot& pending_slot() {
    thread_local PendingSlot slot;
    return slot;
}

// Issue #5294: held across the mint of one value and the push that
// publishes it. A concurrent mark's collect() blocks on the same mutex, so
// it cannot snapshot a slot whose value has not reached the registry yet -
// the window that freed a receiver's table between (hash) and the push.
struct CreationGuard {
    CreationGuard()
        : lock_(detail::registry_mutex()) {}
    ~CreationGuard() = default;
    CreationGuard(const CreationGuard&) = delete;
    CreationGuard& operator=(const CreationGuard&) = delete;

private:
    std::unique_lock<std::recursive_mutex> lock_;
};

// Held by a reclaim across collect() and the pair/string size sample.
// Codec mints take this mutex before they allocate (CreationGuard), so a
// slot below the sampled size is already in the collected roots, and a slot
// allocated after the sample is past that size. Dropping the mutex between
// the two lets a decode publish a cons the collect missed and the wipe then
// clears: the outer list arrives as (1 ()), or the key string is released
// and hash-ref misses while hash-length stays 1.
struct RegistryLock {
    RegistryLock()
        : lock_(detail::registry_mutex()) {}
    ~RegistryLock() = default;
    RegistryLock(const RegistryLock&) = delete;
    RegistryLock& operator=(const RegistryLock&) = delete;

private:
    std::unique_lock<std::recursive_mutex> lock_;
};

// Issue #5928: a frame either publishes every value it mints to the registry
// before it can be swept (Registered: the channel/JSON codec does this under
// CreationGuard), or it keeps values only in a C++ frame that the registry
// cannot name (Deferred: (eval ...) builds a FlatAST, aura_ext batches its
// roots). Only Deferred frames block the collector; Registered frames let it
// run because collect() under the same mutex sees everything they made.
enum class FrameRooting : std::uint8_t { Deferred, Registered };

// One in-flight top-level decode. Nested decodes reuse the frame: a child
// value must stay rooted while its parent attaches it.
class ScopedFrame {
public:
    explicit ScopedFrame(FrameRooting rooting = FrameRooting::Deferred)
        : blocks_(rooting == FrameRooting::Deferred) {
        if (blocks_)
            detail::standdown_count().fetch_add(1, std::memory_order_acq_rel);
        detail::active_count().fetch_add(1, std::memory_order_acq_rel);
        const std::scoped_lock<std::recursive_mutex> registry_lock(detail::registry_mutex());
        detail::frames()[frame_id];
    }
    ~ScopedFrame() {
        const std::scoped_lock<std::recursive_mutex> registry_lock(detail::registry_mutex());
        detail::frames().erase(frame_id);
        detail::frame_hash_slots().erase(frame_id);
        detail::active_count().fetch_sub(1, std::memory_order_acq_rel);
        if (blocks_)
            detail::standdown_count().fetch_sub(1, std::memory_order_acq_rel);
    }
    ScopedFrame(const ScopedFrame&) = delete;
    ScopedFrame& operator=(const ScopedFrame&) = delete;
    ScopedFrame(ScopedFrame&&) = delete;
    ScopedFrame& operator=(ScopedFrame&&) = delete;

    [[nodiscard]] std::uint64_t id() const { return frame_id; }

private:
    const bool blocks_ = true;
    const std::uint64_t frame_id = detail::next_frame_id().fetch_add(1, std::memory_order_relaxed);
};

// Raw EvalValue bit patterns (#907: one tagged int64); the evaluator wraps
// them back into types::EvalValue, so the messaging partition and the
// reclaim need no shared value type here.
inline void push(std::uint64_t frame_id, std::int64_t raw) {
    const std::scoped_lock<std::recursive_mutex> registry_lock(detail::registry_mutex());
    detail::frames()[frame_id].push_back(raw);
}

// Issue #5841: one lock for a batch (aura_ext calls root every value
// they make; one lock per value dominated a 10k-row decode).
inline void push_many(std::uint64_t frame_id, const std::int64_t* raw, std::size_t n) {
    if (n == 0)
        return;
    const std::scoped_lock<std::recursive_mutex> registry_lock(detail::registry_mutex());
    auto& frame = detail::frames()[frame_id];
    // Same half-open range as raw+n. Pointer arithmetic is a new
    // module-tidy key on this header (no baseline entry).
    const std::span<const std::int64_t> words(raw, n);
    frame.insert(frame.end(), words.begin(), words.end());
}

inline void push_hash_slot(std::uint64_t frame_id, std::uint64_t hidx) {
    const std::scoped_lock<std::recursive_mutex> registry_lock(detail::registry_mutex());
    detail::frame_hash_slots()[frame_id].push_back(hidx);
}

[[nodiscard]] inline bool is_hash_slot_protected(std::uint64_t hidx) {
    const std::shared_lock<std::shared_mutex> lock(detail::protected_mutex());
    return detail::protected_counts().contains(hidx);
}

// True while any decode is in flight.
inline bool active() {
    return detail::active_count().load(std::memory_order_acquire) > 0;
}

// Issue #5928: true while a frame holds values the registry cannot name
// (an (eval ...) FlatAST, a batched aura_ext call). Only these frames make a
// collector stand down; a Registered codec frame is collected through
// collect() and no longer starves the process-wide reclaim.
inline bool collection_blocked() {
    return detail::standdown_count().load(std::memory_order_acquire) > 0;
}

inline void publish_result(std::int64_t raw) {
    const std::scoped_lock<std::recursive_mutex> registry_lock(detail::registry_mutex());
    auto& pending = pending_slot().values();
    pending.clear();
    pending.push_back(raw);
}

// Issue #5294: keep the WHOLE payload the decode just built rooted until the
// next channel call. The root value alone leaves inner hashes reachable only
// through pair slots, and a walk that misses them there hands the caller an
// empty table inside an otherwise intact list. The datum recv path must not
// follow this with publish_result: that keeps only the root word and drops
// the inner conses, strings and hashes just published.
inline void publish_frame(std::uint64_t frame_id) {
    const std::scoped_lock<std::recursive_mutex> registry_lock(detail::registry_mutex());
    const auto frame_it = detail::frames().find(frame_id);
    auto& slot = pending_slot();
    slot.values().clear();
    if (frame_it != detail::frames().end())
        slot.values() = frame_it->second;
    // Hand this thread's slot protection over to the new payload: only the
    // calling thread's previous slots are released, so another fiber's
    // publish cannot drop a payload this fiber just received.
    const auto slot_it = detail::frame_hash_slots().find(frame_id);
    const std::unique_lock<std::shared_mutex> lock(detail::protected_mutex());
    auto& counts = detail::protected_counts();
    for (const auto hidx : slot.committed_slots()) {
        if (const auto count_it = counts.find(hidx); count_it != counts.end()) {
            if (--count_it->second == 0)
                counts.erase(count_it);
        }
    }
    slot.committed_slots().clear();
    if (slot_it != detail::frame_hash_slots().end()) {
        slot.committed_slots().reserve(slot_it->second.size());
        for (const auto hidx : slot_it->second) {
            ++counts[hidx];
            slot.committed_slots().push_back(hidx);
        }
    }
}

// Appends every in-flight codec value to out. Returns how many were added
// (0 = no decode is running anywhere in the process). Re-locks the registry,
// so a caller already holding RegistryLock can sample heap sizes before the
// lock drops.
inline std::size_t collect(std::vector<std::int64_t>& out) {
    const std::scoped_lock<std::recursive_mutex> registry_lock(detail::registry_mutex());
    std::size_t added = 0;
    for (const auto& [slot_id, raw_slot] : detail::pending_slots()) {
        (void)slot_id;
        const auto* pslot = static_cast<const PendingSlot*>(raw_slot);
        out.insert(out.end(), pslot->values().begin(), pslot->values().end());
        added += pslot->values().size();
    }
    for (const auto& [frame_key, values] : detail::frames()) {
        (void)frame_key;
        out.insert(out.end(), values.begin(), values.end());
        added += values.size();
    }
    return added;
}

} // namespace aura::compiler::codec_inflight_roots

#endif // AURA_COMPILER_CODEC_INFLIGHT_ROOTS_HH_
