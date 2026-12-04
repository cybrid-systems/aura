// ed25519_verify.hh — verify one ed25519 signature (RFC 8032).
//
// Package artifacts are signed over the raw SHA-256 digest. The std/crypto
// wrappers, the rest of the hash suite, and a constant-time implementation
// belong to #5701. This verifier is variable-time and only checks signatures.
#ifndef AURA_COMPILER_ED25519_VERIFY_HH
#define AURA_COMPILER_ED25519_VERIFY_HH

#include <cstddef>
#include <cstdint>

namespace aura::crypto {

[[nodiscard]] bool sha512(const std::uint8_t* data, std::size_t size, std::uint8_t out[64]);

// `signature` is R || S (64 bytes). `public_key` is 32 bytes. A null message
// is accepted when `size` is 0.
[[nodiscard]] bool ed25519_verify(const std::uint8_t* message, std::size_t size,
                                  const std::uint8_t signature[64],
                                  const std::uint8_t public_key[32]);

} // namespace aura::crypto

#endif // AURA_COMPILER_ED25519_VERIFY_HH
