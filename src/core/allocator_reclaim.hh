#pragma once

#include <cstddef>

#if defined(AURA_USE_MIMALLOC)
#include <mimalloc.h>
#elif defined(__GLIBC__)
#include <malloc.h>
#endif

namespace aura::memory {

// Issue #6315: unified allocator page reclamation for mimalloc and glibc fallback.
inline bool reclaim_allocator_pages(bool pressure) noexcept {
#if defined(AURA_USE_MIMALLOC)
    ::mi_collect(pressure);
    return true;
#elif defined(__GLIBC__)
    const std::size_t trim_pad = pressure ? 0u : (4u * 1024u * 1024u);
#if __GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 33)
    const struct mallinfo2 mi = ::mallinfo2();
    const std::size_t min_free = pressure ? (2u * 1024u * 1024u) : (16u * 1024u * 1024u);
    if (mi.fordblks < min_free)
        return false;
#endif
    ::malloc_trim(trim_pad);
    return true;
#else
    (void)pressure;
    return false;
#endif
}

inline void reclaim_allocator_pages_force() noexcept {
#if defined(AURA_USE_MIMALLOC)
    ::mi_collect(true);
#elif defined(__GLIBC__)
    ::malloc_trim(0);
#endif
}

} // namespace aura::memory
