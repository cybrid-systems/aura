#include "core/scale_constants.hh"
// crypto.hh — Issue #5701: minimal cryptography for std/crypto, pure C++26.
//
// SHA-1 / SHA-256 / SHA-512 (one-shot and streaming), HMAC-SHA256/512,
// PBKDF2-HMAC-SHA256, HKDF-SHA256, ed25519 signature verification,
// constant-time comparison and CSPRNG bytes (getrandom(2)).
// No TLS / ciphers / RSA here: those belong to the aura-tls package.
#ifndef AURA_CORE_CRYPTO_HH
#define AURA_CORE_CRYPTO_HH

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace aura::crypto {

using Bytes = std::span<const std::uint8_t>;

// Hash states are plain data: md_update / md_pad in crypto.cpp drive every
// algorithm through the same h / buf / len fields (FIPS 180-4 names).
// NOLINTBEGIN(misc-non-private-member-variables-in-classes, readability-identifier-length)

struct Sha1 {
    static constexpr std::size_t kDigest = 20;
    static constexpr std::size_t kBlock = 64;
    std::array<std::uint32_t, 5> h{};
    std::array<std::uint8_t, ::aura::scale::kBits64> buf{};
    std::uint64_t len = 0; // bytes absorbed
    Sha1() noexcept;
    void update(Bytes data) noexcept;
    std::array<std::uint8_t, kDigest> finish() noexcept;
};

struct Sha256 {
    static constexpr std::size_t kDigest = 32;
    static constexpr std::size_t kBlock = 64;
    std::array<std::uint32_t, 8> h{};
    std::array<std::uint8_t, ::aura::scale::kBits64> buf{};
    std::uint64_t len = 0;
    Sha256() noexcept;
    void update(Bytes data) noexcept;
    std::array<std::uint8_t, kDigest> finish() noexcept;
};

struct Sha512 {
    static constexpr std::size_t kDigest = 64;
    static constexpr std::size_t kBlock = 128;
    std::array<std::uint64_t, 8> h{};
    std::array<std::uint8_t, ::aura::scale::kOneTwentyEight> buf{};
    std::uint64_t len = 0; // < 2^64 bytes is enough for one process
    Sha512() noexcept;
    void update(Bytes data) noexcept;
    std::array<std::uint8_t, kDigest> finish() noexcept;
};

// NOLINTEND(misc-non-private-member-variables-in-classes, readability-identifier-length)

[[nodiscard]] std::vector<std::uint8_t> sha1(Bytes data);
[[nodiscard]] std::vector<std::uint8_t> sha256(Bytes data);
[[nodiscard]] std::vector<std::uint8_t> sha512(Bytes data);

enum class Hash : std::uint8_t { Sha256, Sha512 };

[[nodiscard]] std::vector<std::uint8_t> hmac(Hash alg, Bytes key, Bytes msg);
// PBKDF2-HMAC-SHA256 (RFC 8018). iterations >= 1.
[[nodiscard]] std::vector<std::uint8_t>
pbkdf2_sha256(Bytes password, Bytes salt, std::uint32_t iterations, std::size_t out_len);
// HKDF-SHA256 (RFC 5869). out_len <= 255 * 32; empty result when larger.
[[nodiscard]] std::vector<std::uint8_t> hkdf_sha256(Bytes ikm, Bytes salt, Bytes info,
                                                    std::size_t out_len);

// RFC 8032 Ed25519 verification: pk is 32 bytes, sig 64 bytes. Rejects a
// non-canonical S (S >= L).
[[nodiscard]] bool ed25519_verify(Bytes sig, Bytes msg, Bytes public_key);

// Constant-time equality (length is not secret).
[[nodiscard]] bool ct_equal(Bytes lhs, Bytes rhs) noexcept;

// Fill out with CSPRNG bytes (getrandom(2)); false on failure.
[[nodiscard]] bool random_bytes(std::span<std::uint8_t> out) noexcept;

} // namespace aura::crypto

#endif // AURA_CORE_CRYPTO_HH
