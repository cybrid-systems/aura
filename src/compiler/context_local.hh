// context_local.hh - Issue #6137: owner-bound thread-local cache state.
// A thread reused by a different Evaluator/context must never read a cache
// populated by the previous owner (#6083 class). ContextLocal<T> stamps the
// cache with a caller-supplied owner generation and resets it on mismatch;
// no allocation, no virtual dispatch, and T{} is only evaluated on a miss.
#pragma once
#include <concepts>
#include <cstdint>

namespace aura::compiler {

template <class T>
concept ContextLocalResetable =
    std::default_initializable<T> && std::movable<T> && std::assignable_from<T&, T>;

template <ContextLocalResetable T> class ContextLocal {
public:
    [[nodiscard]] T& get(std::uint64_t owner) noexcept {
        if (owner_ != owner) {
            value_ = T{};
            owner_ = owner;
        }
        return value_;
    }

    [[nodiscard]] const T* try_get(std::uint64_t owner) const noexcept {
        return owner_ == owner ? &value_ : nullptr;
    }

    [[nodiscard]] std::uint64_t owner() const noexcept { return owner_; }

    void clear() noexcept {
        value_ = T{};
        owner_ = 0;
    }

private:
    T value_{};
    std::uint64_t owner_ = 0;
};

} // namespace aura::compiler
