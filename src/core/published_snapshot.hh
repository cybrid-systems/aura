// published_snapshot.hh — Issue #6136: zero-overhead PublishedSnapshot<T>
// (dual-generation reader-counted RCU deferred reclamation, ReadGuard-only access)
// and unified GenerationalHandle<Tag> for slot reuse safety.
//
// Zero-overhead design:
//   * Pure C++26 standard library only; no virtual functions, no std::function,
//     and zero heap allocations on the read path.
//   * PublishedSnapshot<T> constrains T via SnapshotValue<T> and only exposes
//     short-lived, non-copyable, non-movable ReadGuard handles via read().
//   * Invalidation/replacement drains all old-generation readers before freeing
//     the retired snapshot, enforced with C++26 contracts (pre/post/contract_assert)
//     and AURA_HOT_CHECK on hot-path dereferences.
//   * GenerationalHandle<Tag> pairs a slot index with a monotonic per-slot
//     generation so reused EnvFrame / FlatAST slots reject stale handles with an
//     explicit GenerationalError instead of silently reading new contents.
#ifndef AURA_CORE_PUBLISHED_SNAPSHOT_HH
#define AURA_CORE_PUBLISHED_SNAPSHOT_HH

#include <array>
#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <memory>
#include <thread>
#include <type_traits>
#include <utility>

#include "core/cpp26_contract_stats.h"

#if defined(__cpp_contracts)
#define AURA_SNAPSHOT_PRE(...) pre(__VA_ARGS__)
#define AURA_SNAPSHOT_POST(...) post(__VA_ARGS__)
#define AURA_SNAPSHOT_CONTRACT_ASSERT(...) contract_assert(__VA_ARGS__)
#else
#define AURA_SNAPSHOT_PRE(...)
#define AURA_SNAPSHOT_POST(...)
#define AURA_SNAPSHOT_CONTRACT_ASSERT(expr) ((void)sizeof(static_cast<bool>(expr)))
#endif

namespace aura::core {

// ── SnapshotValue concept ───────────────────────────────────────────────────
// Constrains snapshot payloads to non-polymorphic, destructible object types
// that are safe to share immutably across concurrent readers without virtual
// dispatch.
template <typename T>
concept SnapshotValue = std::is_object_v<T> && !std::is_pointer_v<T> && !std::is_array_v<T> &&
                        !std::is_polymorphic_v<T> && std::destructible<T>;

template <typename F, typename T>
concept SnapshotFactory =
    SnapshotValue<T> && std::invocable<F> &&
    std::same_as<std::remove_cvref_t<std::invoke_result_t<F>>, std::shared_ptr<const T>>;

// ── PublishedSnapshot<T> ────────────────────────────────────────────────────
template <SnapshotValue T> class PublishedSnapshot {
public:
    class ReadGuard {
    public:
        ~ReadGuard() noexcept { release(); }

        ReadGuard(const ReadGuard&) = delete;
        ReadGuard& operator=(const ReadGuard&) = delete;
        ReadGuard(ReadGuard&&) = delete;
        ReadGuard& operator=(ReadGuard&&) = delete;

        [[nodiscard]] bool is_active() const noexcept { return active_; }
        [[nodiscard]] bool has_value() const noexcept { return active_ && ptr_ != nullptr; }
        [[nodiscard]] explicit operator bool() const noexcept { return has_value(); }
        [[nodiscard]] std::uint64_t version() const noexcept { return version_; }

        [[nodiscard]] const T& operator*() const noexcept
            AURA_SNAPSHOT_PRE(is_active() && ptr_ != nullptr) {
            AURA_HOT_CHECK(active_ && ptr_ != nullptr);
            return *ptr_;
        }

        [[nodiscard]] const T* operator->() const noexcept
            AURA_SNAPSHOT_PRE(is_active() && ptr_ != nullptr) {
            AURA_HOT_CHECK(active_ && ptr_ != nullptr);
            return ptr_;
        }

        void release() noexcept AURA_SNAPSHOT_POST(!is_active()) {
            if (!active_)
                return;
            active_ = false;
            ptr_ = nullptr;
            const std::uint32_t prev =
                snapshot_.reader_counter(slot_).fetch_sub(1U, std::memory_order_release);
            AURA_SNAPSHOT_CONTRACT_ASSERT(prev > 0U);
            if (prev == 0U)
                std::abort();
        }

    private:
        friend class PublishedSnapshot<T>;

        explicit ReadGuard(const PublishedSnapshot& snapshot) noexcept
            : snapshot_(snapshot) {
            acquire();
        }

        void acquire() noexcept AURA_SNAPSHOT_POST(is_active()) {
            for (;;) {
                const std::uint8_t cur_gen = snapshot_.gen_.load(std::memory_order_acquire) & 1U;
                snapshot_.reader_counter(cur_gen).fetch_add(1U, std::memory_order_seq_cst);
                if ((snapshot_.gen_.load(std::memory_order_acquire) & 1U) == cur_gen) {
                    slot_ = cur_gen;
                    active_ = true;
                    ptr_ = snapshot_.ptr_.load(std::memory_order_acquire);
                    version_ = snapshot_.version_.load(std::memory_order_acquire);
                    AURA_HOT_CHECK(snapshot_.reader_counter(slot_).load(std::memory_order_relaxed) >
                                   0U);
                    return;
                }
                snapshot_.reader_counter(cur_gen).fetch_sub(1U, std::memory_order_release);
            }
        }

        const PublishedSnapshot& snapshot_;
        const T* ptr_ = nullptr;
        std::uint64_t version_ = 0;
        std::uint8_t slot_ = 0;
        bool active_ = false;
    };

    PublishedSnapshot() noexcept = default;

    PublishedSnapshot(const PublishedSnapshot& other) noexcept {
        if (other.ptr_.load(std::memory_order_acquire) != nullptr) {
            const SpinLockGuard guard(other.build_lock_);
            owner_ = other.owner_;
            ptr_.store(owner_.get(), std::memory_order_release);
            version_.store(owner_ ? 1ULL : 0ULL, std::memory_order_release);
        }
    }

    PublishedSnapshot& operator=(const PublishedSnapshot& other) noexcept {
        if (this == &other)
            return *this;
        std::shared_ptr<const T> snap = other.snapshot_shared();
        (void)publish(std::move(snap));
        return *this;
    }

    PublishedSnapshot(PublishedSnapshot&& other) noexcept {
        std::shared_ptr<const T> stolen = other.take_owner_drained();
        owner_ = std::move(stolen);
        ptr_.store(owner_.get(), std::memory_order_release);
        version_.store(owner_ ? 1ULL : 0ULL, std::memory_order_release);
    }

    PublishedSnapshot& operator=(PublishedSnapshot&& other) noexcept {
        if (this == &other)
            return *this;
        std::shared_ptr<const T> stolen = other.take_owner_drained();
        (void)publish(std::move(stolen));
        return *this;
    }

    ~PublishedSnapshot() noexcept {
        AURA_SNAPSHOT_CONTRACT_ASSERT(readers_[0].load(std::memory_order_acquire) == 0U &&
                                      readers_[1].load(std::memory_order_acquire) == 0U);
    }

    // Read-only access: returns a stack-scoped, non-copyable ReadGuard (zero heap allocation).
    [[nodiscard]] ReadGuard read() const noexcept { return ReadGuard(*this); }

    [[nodiscard]] bool is_published() const noexcept {
        return ptr_.load(std::memory_order_acquire) != nullptr;
    }

    [[nodiscard]] std::uint64_t version() const noexcept {
        return version_.load(std::memory_order_acquire);
    }

    // Atomically publishes a new immutable snapshot, draining all readers on the
    // previous generation before releasing the retired snapshot outside the lock.
    std::uint64_t publish(std::shared_ptr<const T> next) const noexcept {
        std::shared_ptr<const T> old_owner;
        std::uint64_t new_ver = 0;
        {
            const SpinLockGuard guard(build_lock_);
            new_ver = publish_locked(std::move(next), old_owner);
        }
        old_owner.reset();
        return new_ver;
    }

    void invalidate() const noexcept { (void)publish(nullptr); }
    void reset() const noexcept { invalidate(); }

    // Ensures a snapshot is published (double-checked under build_lock_).
    // Caller must NOT hold an active ReadGuard on this PublishedSnapshot on the same thread.
    template <SnapshotFactory<T> Factory> bool ensure(Factory&& factory) const noexcept {
        if (ptr_.load(std::memory_order_acquire) != nullptr)
            return true;
        std::shared_ptr<const T> old_owner;
        bool published_ok = false;
        {
            const SpinLockGuard guard(build_lock_);
            if (ptr_.load(std::memory_order_relaxed) != nullptr)
                return true;
            try {
                auto built = std::forward<Factory>(factory)();
                if (built) {
                    (void)publish_locked(std::move(built), old_owner);
                    published_ok = true;
                }
            } catch (...) {
                published_ok = false;
            }
        }
        old_owner.reset();
        return published_ok;
    }

    // Double-checked freshness ensure: if the current snapshot is absent or fails
    // is_fresh(*cur), builds and publishes a replacement while draining old readers.
    // Caller must NOT hold an active ReadGuard on this PublishedSnapshot on the same thread.
    template <typename IsFreshPred, SnapshotFactory<T> Factory>
        requires std::predicate<IsFreshPred, const T&>
    bool ensure_fresh(const IsFreshPred& is_fresh, Factory&& factory) const noexcept {
        std::shared_ptr<const T> old_owner;
        bool published_ok = false;
        {
            const SpinLockGuard guard(build_lock_);
            const T* cur = ptr_.load(std::memory_order_relaxed);
            if (cur != nullptr && is_fresh(*cur))
                return true;
            try {
                auto built = std::forward<Factory>(factory)();
                if (built) {
                    (void)publish_locked(std::move(built), old_owner);
                    published_ok = true;
                }
            } catch (...) {
                published_ok = false;
            }
        }
        old_owner.reset();
        return published_ok;
    }

    // Rebuilds and publishes only if the snapshot version still matches expected_version
    // (or the current snapshot is null). Returns true if a valid snapshot is now published.
    // Caller must NOT hold an active ReadGuard on this PublishedSnapshot on the same thread.
    template <SnapshotFactory<T> Factory>
    bool publish_if_version(std::uint64_t expected_version, Factory&& factory) const noexcept {
        std::shared_ptr<const T> old_owner;
        bool published_ok = false;
        {
            const SpinLockGuard guard(build_lock_);
            if (ptr_.load(std::memory_order_relaxed) != nullptr &&
                version_.load(std::memory_order_relaxed) != expected_version) {
                return true;
            }
            try {
                auto built = std::forward<Factory>(factory)();
                if (built) {
                    (void)publish_locked(std::move(built), old_owner);
                    published_ok = true;
                }
            } catch (...) {
                published_ok = false;
            }
        }
        old_owner.reset();
        return published_ok;
    }

    // Returns a shared_ptr copy of the currently published snapshot (for cross-object
    // snapshot transfer such as Env -> EnvFrame).
    [[nodiscard]] std::shared_ptr<const T> snapshot_shared() const noexcept {
        if (ptr_.load(std::memory_order_acquire) == nullptr)
            return nullptr;
        const SpinLockGuard guard(build_lock_);
        return owner_;
    }

    // Diagnostic helper for tests/contracts.
    [[nodiscard]] std::uint32_t active_readers_approx() const noexcept {
        return readers_[0].load(std::memory_order_acquire) +
               readers_[1].load(std::memory_order_acquire);
    }

private:
    class SpinLockGuard {
    public:
        explicit SpinLockGuard(std::atomic<std::uint8_t>& lock) noexcept
            : lock_(lock) {
            while (lock_.exchange(1U, std::memory_order_acquire) != 0U)
                std::this_thread::yield();
        }
        ~SpinLockGuard() noexcept { lock_.store(0U, std::memory_order_release); }
        SpinLockGuard(const SpinLockGuard&) = delete;
        SpinLockGuard& operator=(const SpinLockGuard&) = delete;

    private:
        std::atomic<std::uint8_t>& lock_;
    };

    [[nodiscard]] std::atomic<std::uint32_t>& reader_counter(std::uint8_t idx) const noexcept {
        return idx == 0U ? readers_[0] : readers_[1];
    }

    std::uint64_t publish_locked(std::shared_ptr<const T> next,
                                 std::shared_ptr<const T>& old_owner_out) const noexcept {
        const T* raw = next.get();
        old_owner_out = std::move(owner_);
        owner_ = std::move(next);
        const std::uint64_t next_ver = version_.load(std::memory_order_relaxed) + 1ULL;
        version_.store(next_ver, std::memory_order_release);
        ptr_.store(raw, std::memory_order_seq_cst);
        if (old_owner_out) {
            const std::uint8_t old_gen = gen_.fetch_xor(1U, std::memory_order_seq_cst) & 1U;
            std::uint32_t remaining = reader_counter(old_gen).load(std::memory_order_acquire);
            while (remaining != 0U) {
                std::this_thread::yield();
                remaining = reader_counter(old_gen).load(std::memory_order_acquire);
            }
            AURA_SNAPSHOT_CONTRACT_ASSERT(remaining == 0U);
        }
        return next_ver;
    }

    std::shared_ptr<const T> take_owner_drained() const noexcept {
        std::shared_ptr<const T> stolen;
        const SpinLockGuard guard(build_lock_);
        stolen = std::move(owner_);
        const std::uint64_t next_ver = version_.load(std::memory_order_relaxed) + 1ULL;
        version_.store(next_ver, std::memory_order_release);
        ptr_.store(nullptr, std::memory_order_seq_cst);
        if (stolen) {
            const std::uint8_t old_gen = gen_.fetch_xor(1U, std::memory_order_seq_cst) & 1U;
            std::uint32_t remaining = reader_counter(old_gen).load(std::memory_order_acquire);
            while (remaining != 0U) {
                std::this_thread::yield();
                remaining = reader_counter(old_gen).load(std::memory_order_acquire);
            }
            AURA_SNAPSHOT_CONTRACT_ASSERT(remaining == 0U);
        }
        return stolen;
    }

    mutable std::shared_ptr<const T> owner_;
    mutable std::atomic<const T*> ptr_{nullptr};
    mutable std::atomic<std::uint64_t> version_{0};
    mutable std::array<std::atomic<std::uint32_t>, 2> readers_{};
    mutable std::atomic<std::uint8_t> gen_{0};
    mutable std::atomic<std::uint8_t> build_lock_{0};
};

// ── Unified GenerationalHandle<Tag> ─────────────────────────────────────────
enum class GenerationalError : std::uint8_t {
    NullHandle = 1,
    OutOfBounds = 2,
    SlotFree = 3,
    GenerationMismatch = 4,
};

template <typename Tag, std::unsigned_integral IndexT = std::uint32_t,
          std::unsigned_integral GenT = std::uint32_t>
struct GenerationalHandle {
    using tag_type = Tag;
    using index_type = IndexT;
    using generation_type = GenT;

    static constexpr IndexT kInvalidIndex = ~IndexT{0};
    static constexpr GenT kInvalidGeneration = GenT{0};

    constexpr GenerationalHandle() noexcept = default;
    constexpr GenerationalHandle(IndexT slot_index, GenT slot_generation) noexcept
        : index_(slot_index)
        , generation_(slot_generation) {}

    [[nodiscard]] constexpr IndexT index() const noexcept { return index_; }
    [[nodiscard]] constexpr GenT generation() const noexcept { return generation_; }

    [[nodiscard]] constexpr bool is_null() const noexcept {
        return index_ == kInvalidIndex || generation_ == kInvalidGeneration;
    }
    [[nodiscard]] constexpr explicit operator bool() const noexcept { return !is_null(); }
    [[nodiscard]] constexpr bool operator==(const GenerationalHandle&) const noexcept = default;

private:
    IndexT index_ = kInvalidIndex;
    GenT generation_ = kInvalidGeneration;
};

template <std::unsigned_integral GenT = std::uint32_t>
[[nodiscard]] constexpr GenT next_slot_generation(GenT current) noexcept {
    const GenT next = static_cast<GenT>(current + GenT{1});
    return next == GenT{0} ? GenT{1} : next;
}

template <typename Tag, std::unsigned_integral IndexT, std::unsigned_integral GenT>
[[nodiscard]] constexpr std::expected<IndexT, GenerationalError>
validate_generational_handle(GenerationalHandle<Tag, IndexT, GenT> handle, std::size_t arena_size,
                             bool is_free, GenT live_generation) noexcept {
    if (handle.is_null())
        return std::unexpected(GenerationalError::NullHandle);
    if (static_cast<std::size_t>(handle.index()) >= arena_size)
        return std::unexpected(GenerationalError::OutOfBounds);
    if (is_free)
        return std::unexpected(GenerationalError::SlotFree);
    if (handle.generation() != live_generation)
        return std::unexpected(GenerationalError::GenerationMismatch);
    return handle.index();
}

// Contract-checked dereference helper for callers that require a live handle.
template <typename Tag, std::unsigned_integral IndexT, std::unsigned_integral GenT>
[[nodiscard]] constexpr IndexT
checked_generational_index(GenerationalHandle<Tag, IndexT, GenT> handle,
                           GenT live_generation) noexcept
    AURA_SNAPSHOT_PRE(!handle.is_null() && handle.generation() == live_generation) {
    AURA_HOT_CHECK(!handle.is_null() && handle.generation() == live_generation);
    return handle.index();
}

struct EnvFrameHandleTag {};
struct FlatAstNodeHandleTag {};

using EnvFrameHandle = GenerationalHandle<EnvFrameHandleTag, std::uint32_t, std::uint32_t>;
using FlatAstNodeHandle = GenerationalHandle<FlatAstNodeHandleTag, std::uint32_t, std::uint32_t>;

static_assert(!std::is_polymorphic_v<PublishedSnapshot<int>>);
static_assert(!std::is_polymorphic_v<PublishedSnapshot<int>::ReadGuard>);
static_assert(!std::is_copy_constructible_v<PublishedSnapshot<int>::ReadGuard>);
static_assert(!std::is_move_constructible_v<PublishedSnapshot<int>::ReadGuard>);

} // namespace aura::core

#endif // AURA_CORE_PUBLISHED_SNAPSHOT_HH
