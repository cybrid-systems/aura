#include "core/scale_constants.hh"
// worker_tlab_context.hh — Issue #6112: unified per-worker TLAB context.
//
// One cache-line-isolated context per worker thread/evaluator carries the
// Pair/Cell/String TLAB handles plus the atomic MPSC remote-return stack for
// string batches returned by stolen/short-lived fibers. Pure standard library;
// included from the evaluator module and the string heap header.
#ifndef AURA_COMPILER_WORKER_TLAB_CONTEXT_HH
#define AURA_COMPILER_WORKER_TLAB_CONTEXT_HH

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <vector>

// Structural TLAB metadata checks stay suppressed here, matching the
// cell_heap.hh / region_heap.hh convention.
// NOLINTBEGIN(bugprone-easily-swappable-parameters, cppcoreguidelines-owning-memory,
// cppcoreguidelines-pro-bounds-constant-array-index, misc-const-correctness,
// misc-non-private-member-variables-in-classes, modernize-use-auto,
// readability-identifier-length, readability-implicit-bool-conversion)

namespace aura::compiler {

// A closed fiber string batch awaiting absorption into the shared heap's
// claimed/free state. Owned by a StringTlabNode's MPSC stack until drained.
struct StringBatchReturn {
    StringBatchReturn* next = nullptr;
    std::vector<std::uint64_t> slots;
    std::size_t next_index = 0;
    void (*unstamp)(void* ctx, std::span<const std::uint64_t> slots) = nullptr;
    void* unstamp_ctx = nullptr;
};

// Per-worker string TLAB node: an MPSC LIFO of closed batches plus counters.
struct alignas(::aura::scale::kBits64) StringTlabNode {
    static constexpr std::size_t kBatchSlots = 256;
    static constexpr std::size_t kPoolSlots = 2048;

    std::atomic<StringBatchReturn*> remote_head{nullptr};
    std::atomic<std::uint64_t> remote_pushed{0};
    std::atomic<std::uint64_t> remote_absorbed{0};
    std::atomic<bool> detached{false};
    alignas(::aura::scale::kBits64) std::atomic<std::uint64_t> slab_mints{0};
    // Issue #6112: worker-owned claimed pool. pool_mu protects the vector
    // across an owner's lock-free slice borrow and a GC/query drain; refill
    // still takes the shared heap lock only once per kPoolSlots.
    std::mutex pool_mu;
    std::vector<std::uint64_t> pool;
    std::size_t pool_pos = 0;

    void push_return(StringBatchReturn* node) noexcept {
        if (node == nullptr)
            return;
        StringBatchReturn* head = remote_head.load(std::memory_order_relaxed);
        do {
            node->next = head;
        } while (!remote_head.compare_exchange_weak(head, node, std::memory_order_release,
                                                    std::memory_order_relaxed));
        remote_pushed.fetch_add(1, std::memory_order_relaxed);
    }

    [[nodiscard]] StringBatchReturn* take_returns() noexcept {
        return remote_head.exchange(nullptr, std::memory_order_acq_rel);
    }
};

// Unified per-worker context. The owner/instance/epoch triple invalidates the
// cached ids when the evaluator or GC cycle changes; string_node is the
// worker's StringTlabNode (owned by LockedStringHeap) and pair_tlab_node is
// the worker's PairTlabNode (owned by PairTlabRegistry).
struct alignas(::aura::scale::kBits64) WorkerTlabContext {
    static constexpr std::size_t kCellTlabBatch = 64;

    const void* owner = nullptr;
    std::uint64_t instance = 0;
    std::uint64_t epoch = 0;
    std::array<std::size_t, kCellTlabBatch> cell_ids{};
    std::size_t cell_count = 0;
    StringTlabNode* string_node = nullptr;
    void* pair_tlab_node = nullptr;

    void reset_for(const void* new_owner, std::uint64_t new_instance, std::uint64_t new_epoch,
                   StringTlabNode* new_string = nullptr, void* new_pair = nullptr) noexcept {
        owner = new_owner;
        instance = new_instance;
        epoch = new_epoch;
        cell_count = 0;
        string_node = new_string;
        pair_tlab_node = new_pair;
    }
    [[nodiscard]] bool matches(const void* candidate_owner, std::uint64_t candidate_instance,
                               std::uint64_t candidate_epoch) const noexcept {
        return owner == candidate_owner && instance == candidate_instance &&
               epoch == candidate_epoch;
    }
};

// Up to 4 live evaluators per worker thread, mirroring PairTlabTls5740.
inline WorkerTlabContext& worker_tlab_context(const void* owner, std::uint64_t instance) noexcept {
    struct Holder {
        std::array<WorkerTlabContext, 4> entries{};
        std::size_t count = 0;

        WorkerTlabContext& get(const void* owner_in, std::uint64_t instance_in) noexcept {
            for (std::size_t i = 0; i < count; ++i) {
                if (entries[i].owner == owner_in && entries[i].instance == instance_in)
                    return entries[i];
            }
            if (count < entries.size()) {
                auto& slot = entries[count++];
                slot.owner = owner_in;
                slot.instance = instance_in;
                return slot;
            }
            entries[0].owner = owner_in;
            entries[0].instance = instance_in;
            entries[0].cell_count = 0;
            entries[0].epoch = 0;
            entries[0].string_node = nullptr;
            entries[0].pair_tlab_node = nullptr;
            return entries[0];
        }
    };
    static thread_local Holder holder;
    return holder.get(owner, instance);
}

} // namespace aura::compiler

// NOLINTEND(bugprone-easily-swappable-parameters, cppcoreguidelines-owning-memory,
// cppcoreguidelines-pro-bounds-constant-array-index, misc-const-correctness,
// misc-non-private-member-variables-in-classes, modernize-use-auto,
// readability-identifier-length, readability-implicit-bool-conversion)

#endif // AURA_COMPILER_WORKER_TLAB_CONTEXT_HH
