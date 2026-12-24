// simd_kernels.hh - Issue #6176: runtime-dispatched AVX2 / NEON / scalar
// kernels for GC mark-bitmap clearing and core container builtins.
//
// Pure declarations only: implementations and architecture intrinsics live in
// simd_kernels.cpp so C++ module units never include <immintrin.h> or carry
// [[gnu::target(...)]] attributes (GCC rejects target attributes in modules).
#ifndef AURA_CORE_SIMD_KERNELS_HH
#define AURA_CORE_SIMD_KERNELS_HH

#include <cstddef>
#include <cstdint>
#include <span>

namespace aura::simd {

enum class Backend : std::uint8_t {
    Scalar = 0,
    Neon = 1,
    Avx2 = 2,
};

Backend active_backend() noexcept;
const char* backend_name() noexcept;

void fill_zero_bytes(void* dst, std::size_t bytes) noexcept;
void fill_u64(std::span<std::uint64_t> view, std::uint64_t value) noexcept;
void copy_u64(void* dst, const void* src, std::size_t count) noexcept;

} // namespace aura::simd

#endif // AURA_CORE_SIMD_KERNELS_HH
