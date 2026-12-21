#ifndef AURA_CORE_ASAN_ANNOTATIONS_HH
#define AURA_CORE_ASAN_ANNOTATIONS_HH

// Issue #6130: Zero-overhead AddressSanitizer manual poison/unpoison wrappers
// for self-managed heaps (RegionHeap, GC-aware PairHeap/CellHeap slabs, and
// RequestArena). Under non-ASan builds every helper compiles to a constexpr
// no-op with zero runtime cost; under ASan builds freed/reclaimed/reset memory
// is poisoned so dangling-pointer UAF reads/writes report use-after-poison.

#include <concepts>
#include <cstddef>

#include "core/cpp26_contract_stats.h"

#if defined(__SANITIZE_ADDRESS__)
#define AURA_ASAN_ENABLED 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define AURA_ASAN_ENABLED 1
#else
#define AURA_ASAN_ENABLED 0
#endif
#else
#define AURA_ASAN_ENABLED 0
#endif

#if AURA_ASAN_ENABLED
#include <sanitizer/asan_interface.h>
#endif

namespace aura::asan {

inline constexpr bool kEnabled = (AURA_ASAN_ENABLED != 0);

template <class Ptr>
concept RawAddress = std::is_pointer_v<Ptr>;

template <RawAddress Ptr> inline constexpr void poison(Ptr addr, std::size_t size) noexcept {
#if AURA_ASAN_ENABLED
    if (addr == nullptr || size == 0) [[unlikely]]
        return;
    AURA_HOT_CHECK(addr != nullptr);
    ASAN_POISON_MEMORY_REGION(static_cast<const volatile void*>(addr), size);
#else
    (void)addr;
    (void)size;
#endif
}

template <RawAddress Ptr> inline constexpr void unpoison(Ptr addr, std::size_t size) noexcept {
#if AURA_ASAN_ENABLED
    if (addr == nullptr || size == 0) [[unlikely]]
        return;
    AURA_HOT_CHECK(addr != nullptr);
    ASAN_UNPOISON_MEMORY_REGION(static_cast<const volatile void*>(addr), size);
#else
    (void)addr;
    (void)size;
#endif
}

template <RawAddress Ptr>
[[nodiscard]] inline constexpr bool address_is_poisoned(Ptr addr) noexcept {
#if AURA_ASAN_ENABLED
    if (addr == nullptr) [[unlikely]]
        return false;
    return __asan_address_is_poisoned(static_cast<const volatile void*>(addr)) != 0;
#else
    (void)addr;
    return false;
#endif
}

template <RawAddress Ptr>
[[nodiscard]] inline constexpr const void* region_is_poisoned(Ptr beg, std::size_t size) noexcept {
#if AURA_ASAN_ENABLED
    if (beg == nullptr || size == 0) [[unlikely]]
        return nullptr;
    return __asan_region_is_poisoned(const_cast<void*>(static_cast<const void*>(beg)), size);
#else
    (void)beg;
    (void)size;
    return nullptr;
#endif
}

} // namespace aura::asan

#endif // AURA_CORE_ASAN_ANNOTATIONS_HH
