// simd_kernels.cpp - Issue #6176: runtime-dispatched AVX2 / NEON / scalar
// kernels for GC mark-bitmap clearing and core container builtins.
//
// This is deliberately a non-module translation unit: GCC 16 rejects
// [[gnu::target(...)]] attributes anywhere in a module unit (including the
// global module fragment), so all intrinsics and target attributes live here.
#include "core/simd_kernels.hh"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

#if defined(__aarch64__)
#include <arm_neon.h>
#elif defined(__x86_64__)
#include <immintrin.h>
#endif

namespace aura::simd {

Backend active_backend() noexcept {
    static const Backend backend = [] {
#if defined(__aarch64__)
        return Backend::Neon;
#elif defined(__x86_64__)
        return __builtin_cpu_supports("avx2") ? Backend::Avx2 : Backend::Scalar;
#else
        return Backend::Scalar;
#endif
    }();
    return backend;
}

const char* backend_name() noexcept {
    switch (active_backend()) {
        case Backend::Neon:
            return "neon";
        case Backend::Avx2:
            return "avx2";
        case Backend::Scalar:
            return "scalar";
    }
    return "scalar";
}

#if defined(__x86_64__)
namespace detail {

    namespace {

        struct CopyU64SpanPair {
            std::span<std::uint64_t> dst;
            std::span<const std::uint64_t> src;
        };

        [[gnu::noinline, gnu::target("avx2")]] void
        fill_zero_bytes_avx2(std::span<std::uint8_t> view) noexcept {
            std::size_t index = 0;
            const __m256i zero = _mm256_setzero_si256();
            for (; index + 32 <= view.size(); index += 32) {
                std::memcpy(view.subspan(index, 32).data(), &zero, sizeof(zero));
            }
            for (; index < view.size(); ++index) {
                view[index] = 0;
            }
        }

        [[gnu::noinline, gnu::target("avx2")]] void fill_u64_avx2(std::span<std::uint64_t> view,
                                                                  std::uint64_t value) noexcept {
            std::size_t index = 0;
            const __m256i duplicated = _mm256_set1_epi64x(static_cast<long long>(value));
            for (; index + 4 <= view.size(); index += 4) {
                std::memcpy(view.subspan(index, 4).data(), &duplicated, sizeof(duplicated));
            }
            for (; index < view.size(); ++index) {
                view[index] = value;
            }
        }

        [[gnu::noinline, gnu::target("avx2")]] void copy_u64_avx2(CopyU64SpanPair args) noexcept {
            const std::size_t count = args.src.size();
            std::size_t index = 0;
            for (; index + 4 <= count; index += 4) {
                __m256i block;
                std::memcpy(&block, args.src.subspan(index, 4).data(), sizeof(block));
                std::memcpy(args.dst.subspan(index, 4).data(), &block, sizeof(block));
            }
            for (; index < count; ++index) {
                args.dst[index] = args.src[index];
            }
        }

    } // namespace

} // namespace detail
#endif

void fill_zero_bytes(void* dst, std::size_t bytes) noexcept {
    if (dst == nullptr || bytes == 0) {
        return;
    }
    const auto view = std::span<std::uint8_t>(static_cast<std::uint8_t*>(dst), bytes);
    std::size_t index = 0;
#if defined(__aarch64__)
    const uint8x16_t zero = vdupq_n_u8(0);
    for (; index + 64 <= bytes; index += 64) {
        vst1q_u8(view.subspan(index, 16).data(), zero);
        vst1q_u8(view.subspan(index + 16, 16).data(), zero);
        vst1q_u8(view.subspan(index + 32, 16).data(), zero);
        vst1q_u8(view.subspan(index + 48, 16).data(), zero);
    }
    for (; index + 16 <= bytes; index += 16) {
        vst1q_u8(view.subspan(index, 16).data(), zero);
    }
#elif defined(__x86_64__)
    if (active_backend() == Backend::Avx2) {
        detail::fill_zero_bytes_avx2(view);
        return;
    }
#endif
    for (; index < bytes; ++index) {
        view[index] = 0;
    }
}

void fill_u64(std::span<std::uint64_t> view, std::uint64_t value) noexcept {
    const std::size_t count = view.size();
    if (view.data() == nullptr || count == 0) {
        return;
    }
    std::size_t index = 0;
#if defined(__aarch64__)
    const uint64x2_t duplicated = vdupq_n_u64(value);
    for (; index + 4 <= count; index += 4) {
        vst1q_u64(view.subspan(index, 2).data(), duplicated);
        vst1q_u64(view.subspan(index + 2, 2).data(), duplicated);
    }
    for (; index + 2 <= count; index += 2) {
        vst1q_u64(view.subspan(index, 2).data(), duplicated);
    }
#elif defined(__x86_64__)
    if (active_backend() == Backend::Avx2) {
        detail::fill_u64_avx2(view, value);
        return;
    }
#endif
    for (; index < count; ++index) {
        view[index] = value;
    }
}

void copy_u64(void* dst, const void* src, std::size_t count) noexcept {
    if (dst == nullptr || src == nullptr || count == 0) {
        return;
    }
    const auto out = std::span<std::uint64_t>(static_cast<std::uint64_t*>(dst), count);
    const auto input_view =
        std::span<const std::uint64_t>(static_cast<const std::uint64_t*>(src), count);
    if (out.data() == input_view.data()) {
        return;
    }
    std::size_t index = 0;
#if defined(__aarch64__)
    for (; index + 4 <= count; index += 4) {
        const uint64x2_t first = vld1q_u64(input_view.subspan(index, 2).data());
        const uint64x2_t second = vld1q_u64(input_view.subspan(index + 2, 2).data());
        vst1q_u64(out.subspan(index, 2).data(), first);
        vst1q_u64(out.subspan(index + 2, 2).data(), second);
    }
    for (; index + 2 <= count; index += 2) {
        vst1q_u64(out.subspan(index, 2).data(), vld1q_u64(input_view.subspan(index, 2).data()));
    }
#elif defined(__x86_64__)
    if (active_backend() == Backend::Avx2) {
        detail::copy_u64_avx2({out, input_view});
        return;
    }
#endif
    for (; index < count; ++index) {
        out[index] = input_view[index];
    }
}

} // namespace aura::simd
