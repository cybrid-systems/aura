// gc_roots.hh — Issue #6135: RootProvider registry + stack RAII root handles
// (Rooted<T> / RootSpan) with C++26 contracts & concepts.
//
// Zero-overhead design:
//   * No virtual dispatch and no std::function: RootProviderRegistry stores
//     fixed-capacity (const void*, fn-ptr) entries generated at compile time
//     via template thunks constrained by concept RootSource<T>.
//   * Rooted<T> and RootSpan are fixed-sizeof stack value types backed by an
//     intrusive doubly-linked list on the active thread/fiber root context:
//     zero heap allocation on construct / move / destroy.
//   * C++26 contracts enforce non-duplicate registration/unregistration,
//     thread/execution-context ownership matching, and paired root depth on
//     LIFO unwind.
//   * Concurrency protocol: RootProviderRegistry uses std::shared_mutex and
//     snapshots its fixed-size array onto the stack before invoking callbacks
//     (zero heap allocation, no lock-order inversion with provider-internal
//     locks). GlobalRootSlotRegistry protects per-context intrusive lists with
//     per-list mutexes; hot-path Rooted/RootSpan ops never touch the global
//     registry lock.
#ifndef AURA_COMPILER_GC_ROOTS_HH_
#define AURA_COMPILER_GC_ROOTS_HH_

#include <algorithm>
#include <array>
#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

#include "core/cpp26_contract_stats.h"
#include "core/fiber_context.hh"
#include "core/ownership.hh"

#if defined(__cpp_contracts)
#define AURA_GC_ROOT_PRE(...) pre(__VA_ARGS__)
#define AURA_GC_ROOT_POST(...) post(__VA_ARGS__)
#define AURA_GC_ROOT_CONTRACT_ASSERT(...) contract_assert(__VA_ARGS__)
#else
#define AURA_GC_ROOT_PRE(...)
#define AURA_GC_ROOT_POST(...)
#define AURA_GC_ROOT_CONTRACT_ASSERT(expr) ((void)sizeof(static_cast<bool>(expr)))
#endif

namespace aura::compiler::gc_roots {

// ── Value concept for Rooted<T> / RootSpan ─────────────────────────────────

template <typename T>
concept RootableValue = std::same_as<std::remove_cvref_t<T>, std::int64_t> ||
                        (std::is_standard_layout_v<std::remove_cvref_t<T>> &&
                         sizeof(std::remove_cvref_t<T>) == sizeof(std::int64_t) &&
                         requires(const std::remove_cvref_t<T>& value) {
                             { value.val } -> std::convertible_to<std::int64_t>;
                         } && std::constructible_from<std::remove_cvref_t<T>, std::int64_t>);

template <RootableValue T>
[[nodiscard]] constexpr std::int64_t to_raw_root_word(const T& value) noexcept {
    if constexpr (std::same_as<std::remove_cvref_t<T>, std::int64_t>) {
        return value;
    } else {
        return static_cast<std::int64_t>(value.val);
    }
}

template <RootableValue T> [[nodiscard]] constexpr T from_raw_root_word(std::int64_t raw) noexcept {
    if constexpr (std::same_as<std::remove_cvref_t<T>, std::int64_t>) {
        return raw;
    } else {
        return T{raw};
    }
}

// ── RootVisitor (non-virtual, function-pointer dispatch) ───────────────────

class RootVisitor {
public:
    using ValueFn = void (*)(void* ctx, std::int64_t raw);
    using FrameFn = void (*)(void* ctx, std::uint32_t frame_id);
    using EnvFn = void (*)(void* ctx, const void* env_ptr);

    constexpr RootVisitor(void* ctx, ValueFn on_value, FrameFn on_frame = nullptr,
                          EnvFn on_env = nullptr, bool initial_snapshot = true) noexcept
        : ctx_(ctx)
        , on_value_(on_value)
        , on_frame_(on_frame)
        , on_env_(on_env)
        , initial_snapshot_(initial_snapshot) {}

    void visit_raw(std::int64_t raw) const {
        AURA_HOT_CHECK(on_value_ != nullptr);
        on_value_(ctx_, raw);
    }

    template <RootableValue T> void visit_value(const T& value) const {
        visit_raw(to_raw_root_word(value));
    }

    void visit_span(std::span<const std::int64_t> raw_values) const {
        AURA_HOT_CHECK(on_value_ != nullptr);
        for (const std::int64_t raw : raw_values)
            on_value_(ctx_, raw);
    }

    void visit_frame(std::uint32_t frame_id) const {
        if (on_frame_ != nullptr)
            on_frame_(ctx_, frame_id);
    }

    void visit_env(const void* env_ptr) const {
        if (env_ptr != nullptr && on_env_ != nullptr)
            on_env_(ctx_, env_ptr);
    }

    [[nodiscard]] constexpr bool is_initial_snapshot() const noexcept { return initial_snapshot_; }

private:
    void* ctx_{nullptr};
    ValueFn on_value_{nullptr};
    FrameFn on_frame_{nullptr};
    EnvFn on_env_{nullptr};
    bool initial_snapshot_{true};
};

// ── RootSource concept ─────────────────────────────────────────────────────

template <typename T>
concept RootSource = requires(const T& source, RootVisitor& visitor) {
    { source.enumerate_roots(visitor) } -> std::same_as<void>;
};

// ── RootProviderRegistry (fixed-capacity static table, zero std::function) ─

class RootProviderRegistry {
public:
    static constexpr std::size_t kMaxProviders = 64;

    struct Entry {
        const void* instance{nullptr};
        void (*enumerate_fn)(const void*, RootVisitor&){nullptr};
        const char* name{nullptr};
    };

    RootProviderRegistry() = default;
    ~RootProviderRegistry() = default;
    RootProviderRegistry(const RootProviderRegistry&) = delete;
    RootProviderRegistry& operator=(const RootProviderRegistry&) = delete;
    RootProviderRegistry(RootProviderRegistry&&) = delete;
    RootProviderRegistry& operator=(RootProviderRegistry&&) = delete;

    template <RootSource T>
    void register_provider(const T& source, const char* name) AURA_GC_ROOT_PRE(name != nullptr) {
        const void* const key = static_cast<const void*>(&source);
        auto thunk = [](const void* raw_src, RootVisitor& visitor) {
            static_cast<const T*>(raw_src)->enumerate_roots(visitor);
        };
        const std::unique_lock lock(mtx_);
        AURA_GC_ROOT_CONTRACT_ASSERT(!contains_locked(key));
        AURA_GC_ROOT_CONTRACT_ASSERT(count_ < kMaxProviders);
        entries_.at(count_++) = Entry{key, thunk, name};
    }

    void unregister_provider(const void* instance) AURA_GC_ROOT_PRE(instance != nullptr) {
        const std::unique_lock lock(mtx_);
        std::size_t found = count_;
        for (std::size_t i = 0; i < count_; ++i) {
            if (entries_.at(i).instance == instance) {
                found = i;
                break;
            }
        }
        AURA_GC_ROOT_CONTRACT_ASSERT(found < count_);
        // Preserve registration order when removing so diagnostics stay stable.
        for (std::size_t i = found + 1; i < count_; ++i)
            entries_.at(i - 1) = entries_.at(i);
        entries_.at(--count_) = Entry{};
    }

    void enumerate_all(RootVisitor& visitor) const {
        std::array<Entry, kMaxProviders> snapshot{};
        std::size_t count = 0;
        {
            const std::shared_lock lock(mtx_);
            count = count_;
            for (std::size_t i = 0; i < count; ++i)
                snapshot.at(i) = entries_.at(i);
        }
        for (std::size_t i = 0; i < count; ++i)
            snapshot.at(i).enumerate_fn(snapshot.at(i).instance, visitor);
    }

    [[nodiscard]] std::size_t size() const noexcept {
        const std::shared_lock lock(mtx_);
        return count_;
    }

    [[nodiscard]] bool contains(const void* instance) const noexcept {
        if (instance == nullptr)
            return false;
        const std::shared_lock lock(mtx_);
        return contains_locked(instance);
    }

    template <typename Fn> void for_each_name(const Fn& callback) const {
        std::array<const char*, kMaxProviders> names{};
        std::size_t count = 0;
        {
            const std::shared_lock lock(mtx_);
            count = count_;
            for (std::size_t i = 0; i < count; ++i)
                names.at(i) = entries_.at(i).name;
        }
        for (std::size_t i = 0; i < count; ++i)
            callback(names.at(i));
    }

private:
    [[nodiscard]] bool contains_locked(const void* instance) const noexcept {
        for (std::size_t i = 0; i < count_; ++i) {
            if (entries_.at(i).instance == instance)
                return true;
        }
        return false;
    }

    mutable std::shared_mutex mtx_{};
    std::array<Entry, kMaxProviders> entries_{};
    std::size_t count_{0};
};

// RAII registration handle for a RootSource bound to a RootProviderRegistry.
template <RootSource T> class ScopedRootProvider {
public:
    ScopedRootProvider(RootProviderRegistry& registry, const T& source, const char* name)
        : registry_(&registry)
        , source_(&source) {
        registry_->register_provider(source, name);
    }

    ~ScopedRootProvider() {
        if (registry_ != nullptr && source_ != nullptr)
            registry_->unregister_provider(source_);
    }

    ScopedRootProvider(const ScopedRootProvider&) = delete;
    ScopedRootProvider& operator=(const ScopedRootProvider&) = delete;

    ScopedRootProvider(ScopedRootProvider&& other) noexcept
        : registry_(std::exchange(other.registry_, nullptr))
        , source_(std::exchange(other.source_, nullptr)) {}

    ScopedRootProvider& operator=(ScopedRootProvider&& other) noexcept {
        if (this != &other) {
            if (registry_ != nullptr && source_ != nullptr)
                registry_->unregister_provider(source_);
            registry_ = std::exchange(other.registry_, nullptr);
            source_ = std::exchange(other.source_, nullptr);
        }
        return *this;
    }

private:
    RootProviderRegistry* registry_{nullptr};
    const T* source_{nullptr};
};

// ── Intrusive per-context root slot list (zero heap alloc for Rooted/Span) ─

struct ThreadRootList;

struct RootNode {
    const std::int64_t* raw_slots{nullptr};
    const std::atomic<std::int64_t>* atomic_slot{nullptr};
    std::uint32_t count{0};
    std::uint32_t expected_depth{0};
    RootNode* prev{nullptr};
    RootNode* next{nullptr};
    ThreadRootList* owner{nullptr};
};

class ThreadRootList {
public:
    void link_head(RootNode& node) noexcept {
        const std::scoped_lock lock(mtx);
        AURA_GC_ROOT_CONTRACT_ASSERT(node.owner == nullptr);
        node.expected_depth = depth;
        node.prev = nullptr;
        node.next = head;
        if (head != nullptr)
            head->prev = &node;
        head = &node;
        ++depth;
        node.owner = this;
    }

    void unlink(RootNode& node) noexcept {
        const std::scoped_lock lock(mtx);
        AURA_GC_ROOT_CONTRACT_ASSERT(node.owner == this);
        AURA_GC_ROOT_CONTRACT_ASSERT(depth > 0);
        if (node.prev == nullptr) {
            // Standard LIFO unwind: root stack depth must match pre-construct depth.
            AURA_GC_ROOT_CONTRACT_ASSERT(depth == node.expected_depth + 1);
            head = node.next;
        } else {
            // Out-of-order unwind (e.g., a moved Rooted destroyed before a newer
            // handle): keep expected_depth exact for nodes closer to head.
            for (RootNode* cursor = node.prev; cursor != nullptr; cursor = cursor->prev) {
                AURA_GC_ROOT_CONTRACT_ASSERT(cursor->expected_depth > 0);
                --cursor->expected_depth;
            }
            node.prev->next = node.next;
        }
        if (node.next != nullptr)
            node.next->prev = node.prev;
        node.prev = nullptr;
        node.next = nullptr;
        node.owner = nullptr;
        --depth;
    }

    void relink_moved(RootNode& from, RootNode& target, const std::int64_t* new_raw_slots,
                      const std::atomic<std::int64_t>* new_atomic_slot,
                      std::uint32_t new_count) noexcept {
        const std::scoped_lock lock(mtx);
        AURA_GC_ROOT_CONTRACT_ASSERT(from.owner == this);
        AURA_GC_ROOT_CONTRACT_ASSERT(target.owner == nullptr);
        target.raw_slots = new_raw_slots;
        target.atomic_slot = new_atomic_slot;
        target.count = new_count;
        target.expected_depth = from.expected_depth;
        target.prev = from.prev;
        target.next = from.next;
        target.owner = this;
        if (target.prev != nullptr)
            target.prev->next = &target;
        else
            head = &target;
        if (target.next != nullptr)
            target.next->prev = &target;
        from.raw_slots = nullptr;
        from.atomic_slot = nullptr;
        from.count = 0;
        from.expected_depth = 0;
        from.prev = nullptr;
        from.next = nullptr;
        from.owner = nullptr;
    }

    void rebind_raw(RootNode& node, const std::int64_t* new_slots,
                    std::uint32_t new_count) noexcept {
        const std::scoped_lock lock(mtx);
        AURA_GC_ROOT_CONTRACT_ASSERT(node.owner == this);
        node.raw_slots = new_slots;
        node.atomic_slot = nullptr;
        node.count = new_count;
    }

    [[nodiscard]] std::uint32_t current_depth() const noexcept {
        const std::scoped_lock lock(mtx);
        return depth;
    }

    void scan(void (*callback)(std::int64_t, void*), void* user_data) const {
        const std::scoped_lock lock(mtx);
        for (const RootNode* cur = head; cur != nullptr; cur = cur->next) {
            if (cur->atomic_slot != nullptr) {
                callback(cur->atomic_slot->load(std::memory_order_acquire), user_data);
            } else if (cur->raw_slots != nullptr) {
                for (const std::int64_t& raw_slot :
                     std::span<const std::int64_t>(cur->raw_slots, cur->count)) {
                    const std::int64_t raw = std::atomic_ref<const std::int64_t>(raw_slot).load(
                        std::memory_order_acquire);
                    callback(raw, user_data);
                }
            }
        }
    }

private:
    mutable std::mutex mtx{};
    RootNode* head{nullptr};
    std::uint32_t depth{0};
};

class GlobalRootSlotRegistry {
public:
    static GlobalRootSlotRegistry& instance() noexcept {
        static ::aura::core::immortal<GlobalRootSlotRegistry> reg;
        return *reg;
    }

    void register_list(ThreadRootList* list) {
        AURA_GC_ROOT_CONTRACT_ASSERT(list != nullptr);
        const std::scoped_lock lock(reg_mtx_);
        for (const auto* existing : lists_) {
            if (existing == list)
                return;
        }
        lists_.push_back(list);
    }

    void unregister_list(ThreadRootList* list) noexcept {
        if (list == nullptr)
            return;
        const std::scoped_lock lock(reg_mtx_);
        for (std::size_t i = 0; i < lists_.size(); ++i) {
            if (lists_[i] == list) {
                lists_[i] = lists_.back();
                lists_.pop_back();
                return;
            }
        }
    }

    void scan_all(void (*callback)(std::int64_t, void*), void* user_data) const {
        if (callback == nullptr)
            return;
        const std::scoped_lock lock(reg_mtx_);
        for (const ThreadRootList* list : lists_)
            list->scan(callback, user_data);
    }

    void enumerate_roots(RootVisitor& visitor) const {
        scan_all([](std::int64_t raw,
                    void* user_data) { static_cast<RootVisitor*>(user_data)->visit_raw(raw); },
                 &visitor);
    }

    [[nodiscard]] static ThreadRootList*& bound_list_slot() noexcept {
        thread_local ThreadRootList* t_bound = nullptr;
        return t_bound;
    }

    static void bind_current_list(ThreadRootList* list) noexcept { bound_list_slot() = list; }

    [[nodiscard]] static ThreadRootList& current_list() noexcept {
        if (ThreadRootList* bound = bound_list_slot(); bound != nullptr)
            return *bound;
        // Fibers may yield and resume on another worker thread, so their root
        // list must live in the fiber Context (swapped in Fiber::resume) rather
        // than in a worker thread_local. A RootSpan/Rooted created inside a
        // native tier call or a suspending primitive must unlink from the same
        // list on whatever worker resumes the fiber.
        if (auto* ctx = aura::core::fiber_ctx::t_ctx_cur; ctx != nullptr) {
            if (ctx->gc_root_list == nullptr) {
                if (auto* list = new (std::nothrow) ThreadRootList()) {
                    GlobalRootSlotRegistry::instance().register_list(list);
                    ctx->gc_root_list = list;
                    ctx->gc_root_list_dispose = [](void* raw) noexcept {
                        auto* owned = static_cast<ThreadRootList*>(raw);
                        GlobalRootSlotRegistry::instance().unregister_list(owned);
                        delete owned;
                    };
                }
            }
            if (auto* list = static_cast<ThreadRootList*>(ctx->gc_root_list))
                return *list;
        }
        class ThreadLocalListGuard {
        public:
            ThreadLocalListGuard() { GlobalRootSlotRegistry::instance().register_list(&list_); }
            ~ThreadLocalListGuard() {
                AURA_GC_ROOT_CONTRACT_ASSERT(list_.current_depth() == 0);
                GlobalRootSlotRegistry::instance().unregister_list(&list_);
            }
            ThreadLocalListGuard(const ThreadLocalListGuard&) = delete;
            ThreadLocalListGuard& operator=(const ThreadLocalListGuard&) = delete;
            [[nodiscard]] ThreadRootList& get() noexcept { return list_; }

        private:
            ThreadRootList list_{};
        };
        thread_local ThreadLocalListGuard guard;
        return guard.get();
    }

    [[nodiscard]] static std::uint32_t current_depth() noexcept {
        return current_list().current_depth();
    }

private:
    mutable std::mutex reg_mtx_{};
    std::vector<ThreadRootList*> lists_{};
};

static_assert(RootSource<GlobalRootSlotRegistry>);

// ── Rooted<T>: fixed-sizeof stack RAII root handle (zero heap allocation) ──

template <RootableValue T> class Rooted {
public:
    Rooted() noexcept
        : slot_(0) {
        node_.atomic_slot = &slot_;
        node_.count = 1;
        GlobalRootSlotRegistry::current_list().link_head(node_);
    }

    explicit Rooted(T value) noexcept
        : slot_(to_raw_root_word(value)) {
        node_.atomic_slot = &slot_;
        node_.count = 1;
        GlobalRootSlotRegistry::current_list().link_head(node_);
    }

    ~Rooted() {
        if (node_.owner != nullptr) {
            AURA_GC_ROOT_CONTRACT_ASSERT(node_.owner == &GlobalRootSlotRegistry::current_list());
            node_.owner->unlink(node_);
        }
    }

    Rooted(const Rooted&) = delete;
    Rooted& operator=(const Rooted&) = delete;

    Rooted(Rooted&& other) noexcept
        : slot_(other.slot_.load(std::memory_order_acquire)) {
        if (other.node_.owner != nullptr) {
            AURA_GC_ROOT_CONTRACT_ASSERT(other.node_.owner ==
                                         &GlobalRootSlotRegistry::current_list());
            GlobalRootSlotRegistry::current_list().relink_moved(other.node_, node_, nullptr, &slot_,
                                                                1);
        }
    }

    Rooted& operator=(Rooted&& other) noexcept {
        if (this == &other)
            return *this;
        if (node_.owner != nullptr) {
            AURA_GC_ROOT_CONTRACT_ASSERT(node_.owner == &GlobalRootSlotRegistry::current_list());
            node_.owner->unlink(node_);
        }
        slot_.store(other.slot_.load(std::memory_order_acquire), std::memory_order_release);
        if (other.node_.owner != nullptr) {
            AURA_GC_ROOT_CONTRACT_ASSERT(other.node_.owner ==
                                         &GlobalRootSlotRegistry::current_list());
            GlobalRootSlotRegistry::current_list().relink_moved(other.node_, node_, nullptr, &slot_,
                                                                1);
        }
        return *this;
    }

    Rooted& operator=(T value) noexcept {
        set(value);
        return *this;
    }

    void set(T value) noexcept { slot_.store(to_raw_root_word(value), std::memory_order_release); }

    [[nodiscard]] T get() const noexcept {
        return from_raw_root_word<T>(slot_.load(std::memory_order_acquire));
    }

    [[nodiscard]] std::int64_t raw() const noexcept {
        return slot_.load(std::memory_order_acquire);
    }

    [[nodiscard]] explicit operator T() const noexcept { return get(); }

    [[nodiscard]] bool is_rooted() const noexcept { return node_.owner != nullptr; }

private:
    std::atomic<std::int64_t> slot_{0};
    RootNode node_{};
};

// ── RootSpan: fixed-sizeof stack RAII contiguous root span (zero heap alloc)

class RootSpan {
public:
    RootSpan() noexcept = default;

    RootSpan(const std::int64_t* slots, std::size_t count) noexcept {
        if (slots != nullptr && count > 0) {
            node_.raw_slots = slots;
            node_.count = static_cast<std::uint32_t>(count);
            GlobalRootSlotRegistry::current_list().link_head(node_);
        }
    }

    explicit RootSpan(std::span<const std::int64_t> slots) noexcept
        : RootSpan(slots.data(), slots.size()) {}

    template <RootableValue T>
        requires(!std::same_as<std::remove_cvref_t<T>, std::int64_t>)
    explicit RootSpan(std::span<const T> slots) noexcept
        : RootSpan(reinterpret_cast<const std::int64_t*>(slots.data()), slots.size()) {
        static_assert(sizeof(T) == sizeof(std::int64_t));
    }

    ~RootSpan() {
        if (node_.owner != nullptr) {
            AURA_GC_ROOT_CONTRACT_ASSERT(node_.owner == &GlobalRootSlotRegistry::current_list());
            node_.owner->unlink(node_);
        }
    }

    RootSpan(const RootSpan&) = delete;
    RootSpan& operator=(const RootSpan&) = delete;

    RootSpan(RootSpan&& other) noexcept {
        if (other.node_.owner != nullptr) {
            AURA_GC_ROOT_CONTRACT_ASSERT(other.node_.owner ==
                                         &GlobalRootSlotRegistry::current_list());
            GlobalRootSlotRegistry::current_list().relink_moved(
                other.node_, node_, other.node_.raw_slots, nullptr, other.node_.count);
        }
    }

    RootSpan& operator=(RootSpan&& other) noexcept {
        if (this == &other)
            return *this;
        if (node_.owner != nullptr) {
            AURA_GC_ROOT_CONTRACT_ASSERT(node_.owner == &GlobalRootSlotRegistry::current_list());
            node_.owner->unlink(node_);
        }
        if (other.node_.owner != nullptr) {
            AURA_GC_ROOT_CONTRACT_ASSERT(other.node_.owner ==
                                         &GlobalRootSlotRegistry::current_list());
            GlobalRootSlotRegistry::current_list().relink_moved(
                other.node_, node_, other.node_.raw_slots, nullptr, other.node_.count);
        }
        return *this;
    }

    // Rebind to a new contiguous buffer (e.g. after std::vector growth) in place.
    void rebind(const std::int64_t* slots, std::size_t count) noexcept {
        if (slots == nullptr || count == 0) {
            reset();
            return;
        }
        ThreadRootList* const current = &GlobalRootSlotRegistry::current_list();
        if (node_.owner != nullptr) {
            AURA_GC_ROOT_CONTRACT_ASSERT(node_.owner == current);
            current->rebind_raw(node_, slots, static_cast<std::uint32_t>(count));
        } else {
            node_.raw_slots = slots;
            node_.count = static_cast<std::uint32_t>(count);
            current->link_head(node_);
        }
    }

    void rebind(std::span<const std::int64_t> slots) noexcept {
        rebind(slots.data(), slots.size());
    }

    void reset() noexcept {
        if (node_.owner != nullptr) {
            AURA_GC_ROOT_CONTRACT_ASSERT(node_.owner == &GlobalRootSlotRegistry::current_list());
            node_.owner->unlink(node_);
        }
        node_.raw_slots = nullptr;
        node_.count = 0;
    }

    [[nodiscard]] const std::int64_t* data() const noexcept { return node_.raw_slots; }
    [[nodiscard]] std::size_t size() const noexcept { return node_.count; }
    [[nodiscard]] bool empty() const noexcept { return node_.count == 0; }
    [[nodiscard]] bool is_rooted() const noexcept { return node_.owner != nullptr; }

private:
    RootNode node_{};
};

} // namespace aura::compiler::gc_roots

namespace aura::compiler {
using gc_roots::GlobalRootSlotRegistry;
using gc_roots::RootableValue;
using gc_roots::Rooted;
using gc_roots::RootProviderRegistry;
using gc_roots::RootSource;
using gc_roots::RootSpan;
using gc_roots::RootVisitor;
using gc_roots::ScopedRootProvider;
} // namespace aura::compiler

#endif // AURA_COMPILER_GC_ROOTS_HH_
