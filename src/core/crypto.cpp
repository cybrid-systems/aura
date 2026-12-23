#include "core/scale_constants.hh"
// crypto.cpp — Issue #5701: see crypto.hh. Straight-line reference
// implementations of FIPS 180-4, RFC 2104, RFC 8018, RFC 5869 and RFC 8032
// (verification), standard library only.

#include "core/crypto.hh"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

#include <sys/random.h>

// The kernels follow the FIPS 180-4 / RFC 8032 notation (a..h, W, t, limbs)
// and index fixed-size blocks with loop counters; ed25519 field arithmetic
// is signed 64-bit limb math by design (TweetNaCl layout). The KDF
// signatures keep the RFC argument order.
// NOLINTBEGIN(readability-identifier-length, cppcoreguidelines-pro-bounds-constant-array-index,
// cppcoreguidelines-pro-bounds-pointer-arithmetic, bugprone-signed-bitwise,
// bugprone-easily-swappable-parameters)

namespace aura::crypto {

namespace {

    [[nodiscard]] inline std::uint32_t load_be32(const std::uint8_t* p) noexcept {
        return (std::uint32_t{p[0]} << ::aura::scale::kTwentyFour) |
               (std::uint32_t{p[1]} << ::aura::scale::kBits16) | (std::uint32_t{p[2]} << 8) |
               std::uint32_t{p[3]};
    }
    [[nodiscard]] inline std::uint64_t load_be64(const std::uint8_t* p) noexcept {
        return (std::uint64_t{load_be32(p)} << ::aura::scale::kBits32) | load_be32(p + 4);
    }
    inline void store_be32(std::uint8_t* p, std::uint32_t v) noexcept {
        p[0] = static_cast<std::uint8_t>(v >> ::aura::scale::kTwentyFour);
        p[1] = static_cast<std::uint8_t>(v >> ::aura::scale::kBits16);
        p[2] = static_cast<std::uint8_t>(v >> 8);
        p[3] = static_cast<std::uint8_t>(v);
    }
    inline void store_be64(std::uint8_t* p, std::uint64_t v) noexcept {
        store_be32(p, static_cast<std::uint32_t>(v >> ::aura::scale::kBits32));
        store_be32(p + 4, static_cast<std::uint32_t>(v));
    }

    // Shared Merkle–Damgård buffering: absorb data, calling compress per block.
    template <class H, class Compress>
    void md_update(H& s, Bytes data, Compress compress) noexcept {
        if (data.empty())
            return; // empty spans may carry a null data() (memcpy contract)
        auto fill = static_cast<std::size_t>(s.len % H::kBlock);
        s.len += data.size();
        std::size_t i = 0;
        if (fill != 0) {
            const std::size_t take = std::min(H::kBlock - fill, data.size());
            std::memcpy(s.buf.data() + fill, data.data(), take);
            fill += take;
            i = take;
            if (fill < H::kBlock)
                return;
            compress(s, s.buf.data());
        }
        for (; i + H::kBlock <= data.size(); i += H::kBlock)
            compress(s, data.data() + i);
        if (i < data.size())
            std::memcpy(s.buf.data(), data.data() + i, data.size() - i);
    }

    // Pad: 0x80, zeros, then the bit length (len_bytes wide, big-endian).
    template <class H, class Compress>
    void md_pad(H& s, std::size_t len_bytes, Compress compress) noexcept {
        const std::uint64_t bits = s.len * 8;
        auto fill = static_cast<std::size_t>(s.len % H::kBlock);
        s.buf[fill++] = ::aura::scale::kHighBit80;
        if (fill > H::kBlock - len_bytes) {
            std::fill(s.buf.begin() + static_cast<std::ptrdiff_t>(fill), s.buf.end(), 0);
            compress(s, s.buf.data());
            fill = 0;
        }
        std::fill(s.buf.begin() + static_cast<std::ptrdiff_t>(fill), s.buf.end(), 0);
        store_be64(s.buf.data() + H::kBlock - 8, bits); // high 64 bits of a 128-bit length stay 0
        compress(s, s.buf.data());
    }

    // ── SHA-1 ──
    void sha1_compress(Sha1& s, const std::uint8_t* p) noexcept {
        std::array<std::uint32_t, ::aura::scale::kEighty> w{};
        for (int t = 0; t < ::aura::scale::kBits16; ++t)
            w[t] = load_be32(p + (std::size_t{4} * static_cast<std::size_t>(t)));
        for (int t = ::aura::scale::kBits16; t < ::aura::scale::kEighty; ++t)
            w[t] = std::rotl(w[t - 3] ^ w[t - 8] ^ w[t - 14] ^ w[t - ::aura::scale::kBits16], 1);
        auto [a, b, c, d, e] = s.h;
        for (int t = 0; t < ::aura::scale::kEighty; ++t) {
            std::uint32_t f = 0, k = 0;
            if (t < ::aura::scale::kTwenty) {
                f = (b & c) | (~b & d);
                k = 0x5a827999;
            } else if (t < ::aura::scale::kForty) {
                f = b ^ c ^ d;
                k = 0x6ed9eba1;
            } else if (t < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8f1bbcdc;
            } else {
                f = b ^ c ^ d;
                k = 0xca62c1d6;
            }
            const std::uint32_t tmp = std::rotl(a, 5) + f + e + k + w[t];
            e = d;
            d = c;
            c = std::rotl(b, ::aura::scale::kThirty);
            b = a;
            a = tmp;
        }
        s.h[0] += a;
        s.h[1] += b;
        s.h[2] += c;
        s.h[3] += d;
        s.h[4] += e;
    }

    // ── SHA-256 ──
    constexpr std::array<std::uint32_t, 64> kK256{
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4,
        0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe,
        0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f,
        0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
        0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc,
        0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
        0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116,
        0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
        0xc67178f2};

    void sha256_compress(Sha256& s, const std::uint8_t* p) noexcept {
        std::array<std::uint32_t, ::aura::scale::kBits64> w{};
        for (int t = 0; t < ::aura::scale::kBits16; ++t)
            w[t] = load_be32(p + (std::size_t{4} * static_cast<std::size_t>(t)));
        for (int t = ::aura::scale::kBits16; t < ::aura::scale::kBits64; ++t) {
            const auto s0 = std::rotr(w[t - 15], 7) ^
                            std::rotr(w[t - 15], ::aura::scale::kEighteen) ^ (w[t - 15] >> 3);
            const auto s1 = std::rotr(w[t - 2], ::aura::scale::kSeventeen) ^
                            std::rotr(w[t - 2], 19) ^ (w[t - 2] >> 10);
            w[t] = w[t - ::aura::scale::kBits16] + s0 + w[t - 7] + s1;
        }
        auto [a, b, c, d, e, f, g, h] = s.h;
        for (int t = 0; t < ::aura::scale::kBits64; ++t) {
            const auto S1 =
                std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, ::aura::scale::kTwentyFive);
            const auto ch = (e & f) ^ (~e & g);
            const auto t1 = h + S1 + ch + kK256[t] + w[t];
            const auto S0 =
                std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, ::aura::scale::kTwentyTwo);
            const auto maj = (a & b) ^ (a & c) ^ (b & c);
            const auto t2 = S0 + maj;
            h = g;
            g = f;
            f = e;
            e = d + t1;
            d = c;
            c = b;
            b = a;
            a = t1 + t2;
        }
        s.h[0] += a;
        s.h[1] += b;
        s.h[2] += c;
        s.h[3] += d;
        s.h[4] += e;
        s.h[5] += f;
        s.h[6] += g;
        s.h[7] += h;
    }

    // ── SHA-512 ──
    constexpr std::array<std::uint64_t, 80> kK512{
        0x428a2f98d728ae22, 0x7137449123ef65cd, 0xb5c0fbcfec4d3b2f, 0xe9b5dba58189dbbc,
        0x3956c25bf348b538, 0x59f111f1b605d019, 0x923f82a4af194f9b, 0xab1c5ed5da6d8118,
        0xd807aa98a3030242, 0x12835b0145706fbe, 0x243185be4ee4b28c, 0x550c7dc3d5ffb4e2,
        0x72be5d74f27b896f, 0x80deb1fe3b1696b1, 0x9bdc06a725c71235, 0xc19bf174cf692694,
        0xe49b69c19ef14ad2, 0xefbe4786384f25e3, 0x0fc19dc68b8cd5b5, 0x240ca1cc77ac9c65,
        0x2de92c6f592b0275, 0x4a7484aa6ea6e483, 0x5cb0a9dcbd41fbd4, 0x76f988da831153b5,
        0x983e5152ee66dfab, 0xa831c66d2db43210, 0xb00327c898fb213f, 0xbf597fc7beef0ee4,
        0xc6e00bf33da88fc2, 0xd5a79147930aa725, 0x06ca6351e003826f, 0x142929670a0e6e70,
        0x27b70a8546d22ffc, 0x2e1b21385c26c926, 0x4d2c6dfc5ac42aed, 0x53380d139d95b3df,
        0x650a73548baf63de, 0x766a0abb3c77b2a8, 0x81c2c92e47edaee6, 0x92722c851482353b,
        0xa2bfe8a14cf10364, 0xa81a664bbc423001, 0xc24b8b70d0f89791, 0xc76c51a30654be30,
        0xd192e819d6ef5218, 0xd69906245565a910, 0xf40e35855771202a, 0x106aa07032bbd1b8,
        0x19a4c116b8d2d0c8, 0x1e376c085141ab53, 0x2748774cdf8eeb99, 0x34b0bcb5e19b48a8,
        0x391c0cb3c5c95a63, 0x4ed8aa4ae3418acb, 0x5b9cca4f7763e373, 0x682e6ff3d6b2b8a3,
        0x748f82ee5defb2fc, 0x78a5636f43172f60, 0x84c87814a1f0ab72, 0x8cc702081a6439ec,
        0x90befffa23631e28, 0xa4506cebde82bde9, 0xbef9a3f7b2c67915, 0xc67178f2e372532b,
        0xca273eceea26619c, 0xd186b8c721c0c207, 0xeada7dd6cde0eb1e, 0xf57d4f7fee6ed178,
        0x06f067aa72176fba, 0x0a637dc5a2c898a6, 0x113f9804bef90dae, 0x1b710b35131c471b,
        0x28db77f523047d84, 0x32caab7b40c72493, 0x3c9ebe0a15c9bebc, 0x431d67c49c100d4c,
        0x4cc5d4becb3e42b6, 0x597f299cfc657e2a, 0x5fcb6fab3ad6faec, 0x6c44198c4a475817};

    void sha512_compress(Sha512& s, const std::uint8_t* p) noexcept {
        std::array<std::uint64_t, ::aura::scale::kEighty> w{};
        for (int t = 0; t < ::aura::scale::kBits16; ++t)
            w[t] = load_be64(p + (std::size_t{8} * static_cast<std::size_t>(t)));
        for (int t = ::aura::scale::kBits16; t < ::aura::scale::kEighty; ++t) {
            const auto s0 = std::rotr(w[t - 15], 1) ^ std::rotr(w[t - 15], 8) ^ (w[t - 15] >> 7);
            const auto s1 = std::rotr(w[t - 2], 19) ^ std::rotr(w[t - 2], 61) ^ (w[t - 2] >> 6);
            w[t] = w[t - ::aura::scale::kBits16] + s0 + w[t - 7] + s1;
        }
        auto [a, b, c, d, e, f, g, h] = s.h;
        for (int t = 0; t < ::aura::scale::kEighty; ++t) {
            const auto S1 =
                std::rotr(e, 14) ^ std::rotr(e, ::aura::scale::kEighteen) ^ std::rotr(e, 41);
            const auto ch = (e & f) ^ (~e & g);
            const auto t1 = h + S1 + ch + kK512[t] + w[t];
            const auto S0 =
                std::rotr(a, ::aura::scale::kTwentyEight) ^ std::rotr(a, 34) ^ std::rotr(a, 39);
            const auto maj = (a & b) ^ (a & c) ^ (b & c);
            const auto t2 = S0 + maj;
            h = g;
            g = f;
            f = e;
            e = d + t1;
            d = c;
            c = b;
            b = a;
            a = t1 + t2;
        }
        s.h[0] += a;
        s.h[1] += b;
        s.h[2] += c;
        s.h[3] += d;
        s.h[4] += e;
        s.h[5] += f;
        s.h[6] += g;
        s.h[7] += h;
    }

} // namespace

Sha1::Sha1() noexcept
    : h{0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0} {}
void Sha1::update(Bytes data) noexcept {
    md_update(*this, data, sha1_compress);
}
std::array<std::uint8_t, Sha1::kDigest> Sha1::finish() noexcept {
    md_pad(*this, 8, sha1_compress);
    std::array<std::uint8_t, kDigest> out{};
    for (std::size_t i = 0; i < 5; ++i)
        store_be32(out.data() + 4 * i, h[i]);
    return out;
}

Sha256::Sha256() noexcept
    : h{0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19} {}
void Sha256::update(Bytes data) noexcept {
    md_update(*this, data, sha256_compress);
}
std::array<std::uint8_t, Sha256::kDigest> Sha256::finish() noexcept {
    md_pad(*this, 8, sha256_compress);
    std::array<std::uint8_t, kDigest> out{};
    for (std::size_t i = 0; i < 8; ++i)
        store_be32(out.data() + 4 * i, h[i]);
    return out;
}

Sha512::Sha512() noexcept
    : h{0x6a09e667f3bcc908, 0xbb67ae8584caa73b, 0x3c6ef372fe94f82b, 0xa54ff53a5f1d36f1,
        0x510e527fade682d1, 0x9b05688c2b3e6c1f, 0x1f83d9abfb41bd6b, 0x5be0cd19137e2179} {}
void Sha512::update(Bytes data) noexcept {
    md_update(*this, data, sha512_compress);
}
std::array<std::uint8_t, Sha512::kDigest> Sha512::finish() noexcept {
    md_pad(*this, ::aura::scale::kBits16, sha512_compress);
    std::array<std::uint8_t, kDigest> out{};
    for (std::size_t i = 0; i < 8; ++i)
        store_be64(out.data() + 8 * i, h[i]);
    return out;
}

namespace {
    template <class H> std::vector<std::uint8_t> one_shot(Bytes data) {
        H s;
        s.update(data);
        const auto d = s.finish();
        return {d.begin(), d.end()};
    }

    template <class H> std::vector<std::uint8_t> hmac_t(Bytes key, Bytes msg) {
        std::array<std::uint8_t, H::kBlock> k{};
        if (key.size() > H::kBlock) {
            const auto kd = one_shot<H>(key);
            std::copy(kd.begin(), kd.end(), k.begin());
        } else if (!key.empty()) {
            if (!key.empty())
                std::memcpy(k.data(), key.data(), key.size());
        }
        std::array<std::uint8_t, H::kBlock> ipad{}, opad{};
        for (std::size_t i = 0; i < H::kBlock; ++i) {
            ipad[i] = static_cast<std::uint8_t>(k[i] ^ 0x36);
            opad[i] = static_cast<std::uint8_t>(k[i] ^ 0x5c);
        }
        H inner;
        inner.update(ipad);
        inner.update(msg);
        const auto id = inner.finish();
        H outer;
        outer.update(opad);
        outer.update(id);
        const auto od = outer.finish();
        return {od.begin(), od.end()};
    }
} // namespace

std::vector<std::uint8_t> sha1(Bytes data) {
    return one_shot<Sha1>(data);
}
std::vector<std::uint8_t> sha256(Bytes data) {
    return one_shot<Sha256>(data);
}
std::vector<std::uint8_t> sha512(Bytes data) {
    return one_shot<Sha512>(data);
}

std::vector<std::uint8_t> hmac(Hash h, Bytes key, Bytes msg) {
    return h == Hash::Sha256 ? hmac_t<Sha256>(key, msg) : hmac_t<Sha512>(key, msg);
}

std::vector<std::uint8_t> pbkdf2_sha256(Bytes password, Bytes salt, std::uint32_t iterations,
                                        std::size_t out_len) {
    std::vector<std::uint8_t> out;
    out.reserve(out_len);
    std::vector<std::uint8_t> blk(salt.begin(), salt.end());
    blk.resize(salt.size() + 4);
    for (std::uint32_t i = 1; out.size() < out_len; ++i) {
        store_be32(blk.data() + salt.size(), i);
        auto u = hmac(Hash::Sha256, password, blk);
        auto t = u;
        for (std::uint32_t c = 1; c < iterations; ++c) {
            u = hmac(Hash::Sha256, password, u);
            for (std::size_t j = 0; j < t.size(); ++j)
                t[j] ^= u[j];
        }
        const std::size_t take = std::min(t.size(), out_len - out.size());
        out.insert(out.end(), t.begin(), t.begin() + static_cast<std::ptrdiff_t>(take));
    }
    return out;
}

std::vector<std::uint8_t> hkdf_sha256(Bytes ikm, Bytes salt, Bytes info, std::size_t out_len) {
    if (out_len > ::aura::scale::kMaskFF * Sha256::kDigest)
        return {};
    std::array<std::uint8_t, Sha256::kDigest> zero{};
    const auto prk = hmac(Hash::Sha256, salt.empty() ? Bytes(zero) : salt, ikm);
    std::vector<std::uint8_t> out;
    out.reserve(out_len);
    std::vector<std::uint8_t> t;
    for (std::uint8_t i = 1; out.size() < out_len; ++i) {
        std::vector<std::uint8_t> m(t);
        m.insert(m.end(), info.begin(), info.end());
        m.push_back(i);
        t = hmac(Hash::Sha256, prk, m);
        const std::size_t take = std::min(t.size(), out_len - out.size());
        out.insert(out.end(), t.begin(), t.begin() + static_cast<std::ptrdiff_t>(take));
    }
    return out;
}

bool ct_equal(Bytes a, Bytes b) noexcept {
    if (a.size() != b.size())
        return false;
    volatile std::uint8_t acc = 0;
    for (std::size_t i = 0; i < a.size(); ++i)
        acc = static_cast<std::uint8_t>(acc | (a[i] ^ b[i]));
    return acc == 0;
}

bool random_bytes(std::span<std::uint8_t> out) noexcept {
    std::size_t done = 0;
    while (done < out.size()) {
        const auto n = ::getrandom(out.data() + done, out.size() - done, 0);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        done += static_cast<std::size_t>(n);
    }
    return true;
}

// ── Ed25519 verification (RFC 8032) ──
// Field elements mod 2^255-19 in 16 signed 16-bit limbs (TweetNaCl layout),
// all products fit int64. Constant-time in the field ops; verification
// takes public inputs only.
namespace {
    using gf = std::array<std::int64_t, ::aura::scale::kBits16>;

    constexpr gf kGf0{};
    constexpr gf kGf1{1};
    constexpr gf kD{0x78a3, 0x1359, 0x4dca, 0x75eb, 0xd8ab, 0x4141, 0x0a4d, 0x0070,
                    0xe898, 0x7779, 0x4079, 0x8cc7, 0xfe73, 0x2b6f, 0x6cee, 0x5203};
    constexpr gf kD2{0xf159, 0x26b2, 0x9b94, 0xebd6, 0xb156, 0x8283, 0x149a, 0x00e0,
                     0xd130, 0xeef3, 0x80f2, 0x198e, 0xfce7, 0x56df, 0xd9dc, 0x2406};
    constexpr gf kX{0xd51a, 0x8f25, 0x2d60, 0xc956, 0xa7b2, 0x9525, 0xc760, 0x692c,
                    0xdc5c, 0xfdd6, 0xe231, 0xc0a4, 0x53fe, 0xcd6e, 0x36d3, 0x2169};
    constexpr gf kY{0x6658, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666,
                    0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666};
    constexpr gf kI{0xa0b0, 0x4a0e, 0x1b27, 0xc4ee, 0xe478, 0xad2f, 0x1806, 0x2f43,
                    0xd7a7, 0x3dfb, 0x0099, 0x2b4d, 0xdf0b, 0x4fc1, 0x2480, 0x2b83};
    // Group order L, little-endian.
    constexpr std::array<std::int64_t, 32> kL{0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58,
                                              0xd6, 0x9c, 0xf7, 0xa2, 0xde, 0xf9, 0xde, 0x14,
                                              0,    0,    0,    0,    0,    0,    0,    0,
                                              0,    0,    0,    0,    0,    0,    0,    0x10};

    void car25519(gf& o) noexcept {
        for (int i = 0; i < ::aura::scale::kBits16; ++i) {
            o[i] += std::int64_t{1} << ::aura::scale::kBits16;
            const std::int64_t c = o[i] >> ::aura::scale::kBits16;
            if (i < 15)
                o[i + 1] += c - 1;
            else
                o[0] += 38 * (c - 1);
            o[i] -= c * (std::int64_t{1} << ::aura::scale::kBits16);
        }
    }
    void sel25519(gf& p, gf& q, int b) noexcept {
        const std::int64_t c = ~(std::int64_t{b} - 1);
        for (int i = 0; i < ::aura::scale::kBits16; ++i) {
            const std::int64_t t = c & (p[i] ^ q[i]);
            p[i] ^= t;
            q[i] ^= t;
        }
    }
    void pack25519(std::uint8_t* o, const gf& n) noexcept {
        gf m{}, t = n;
        car25519(t);
        car25519(t);
        car25519(t);
        for (int j = 0; j < 2; ++j) {
            m[0] = t[0] - 0xffed;
            for (int i = 1; i < 15; ++i) {
                m[i] = t[i] - 0xffff - ((m[i - 1] >> ::aura::scale::kBits16) & 1);
                m[i - 1] &= 0xffff;
            }
            m[15] = t[15] - 0x7fff - ((m[14] >> ::aura::scale::kBits16) & 1);
            const int b = static_cast<int>((m[15] >> ::aura::scale::kBits16) & 1);
            m[14] &= 0xffff;
            sel25519(t, m, 1 - b);
        }
        for (int i = 0; i < ::aura::scale::kBits16; ++i) {
            o[2 * i] = static_cast<std::uint8_t>(t[i] & 0xff);
            o[2 * i + 1] = static_cast<std::uint8_t>(t[i] >> 8);
        }
    }
    bool neq25519(const gf& a, const gf& b) noexcept {
        std::array<std::uint8_t, ::aura::scale::kBits32> c{}, d{};
        pack25519(c.data(), a);
        pack25519(d.data(), b);
        return !ct_equal(c, d);
    }
    int par25519(const gf& a) noexcept {
        std::array<std::uint8_t, ::aura::scale::kBits32> d{};
        pack25519(d.data(), a);
        return d[0] & 1;
    }
    void unpack25519(gf& o, const std::uint8_t* n) noexcept {
        for (int i = 0; i < ::aura::scale::kBits16; ++i)
            o[i] = n[2 * i] + (std::int64_t{n[2 * i + 1]} << 8);
        o[15] &= 0x7fff;
    }
    void A(gf& o, const gf& a, const gf& b) noexcept {
        for (int i = 0; i < ::aura::scale::kBits16; ++i)
            o[i] = a[i] + b[i];
    }
    void Z(gf& o, const gf& a, const gf& b) noexcept {
        for (int i = 0; i < ::aura::scale::kBits16; ++i)
            o[i] = a[i] - b[i];
    }
    void M(gf& o, const gf& a, const gf& b) noexcept {
        std::array<std::int64_t, ::aura::scale::kThirtyOne> t{};
        for (int i = 0; i < ::aura::scale::kBits16; ++i)
            for (int j = 0; j < ::aura::scale::kBits16; ++j)
                t[i + j] += a[i] * b[j];
        for (int i = 0; i < 15; ++i)
            t[i] += 38 * t[i + ::aura::scale::kBits16];
        for (int i = 0; i < ::aura::scale::kBits16; ++i)
            o[i] = t[i];
        car25519(o);
        car25519(o);
    }
    void S(gf& o, const gf& a) noexcept {
        M(o, a, a);
    }
    void pow2523(gf& o, const gf& i) noexcept {
        gf c = i;
        for (int a = 250; a >= 0; --a) {
            S(c, c);
            if (a != 1)
                M(c, c, i);
        }
        o = c;
    }
    void inv25519(gf& o, const gf& i) noexcept {
        gf c = i;
        for (int a = 253; a >= 0; --a) {
            S(c, c);
            if (a != 2 && a != 4)
                M(c, c, i);
        }
        o = c;
    }

    using Point = std::array<gf, 4>; // extended coordinates X Y Z T

    void add(Point& p, const Point& q) noexcept {
        gf a, b, c, d, t, e, f, g, h;
        Z(a, p[1], p[0]);
        Z(t, q[1], q[0]);
        M(a, a, t);
        A(b, p[0], p[1]);
        A(t, q[0], q[1]);
        M(b, b, t);
        M(c, p[3], q[3]);
        M(c, c, kD2);
        M(d, p[2], q[2]);
        A(d, d, d);
        Z(e, b, a);
        Z(f, d, c);
        A(g, d, c);
        A(h, b, a);
        M(p[0], e, f);
        M(p[1], h, g);
        M(p[2], g, f);
        M(p[3], e, h);
    }
    void cswap(Point& p, Point& q, int b) noexcept {
        for (int i = 0; i < 4; ++i)
            sel25519(p[i], q[i], b);
    }
    void pack(std::uint8_t* r, const Point& p) noexcept {
        gf tx, ty, zi;
        inv25519(zi, p[2]);
        M(tx, p[0], zi);
        M(ty, p[1], zi);
        pack25519(r, ty);
        r[31] = static_cast<std::uint8_t>(r[31] ^ (par25519(tx) << 7));
    }
    void scalarmult(Point& p, Point& q, const std::uint8_t* s) noexcept {
        p = Point{kGf0, kGf1, kGf1, kGf0};
        for (int i = ::aura::scale::kMaskFF; i >= 0; --i) {
            const int b = (s[i / 8] >> (i & 7)) & 1;
            cswap(p, q, b);
            add(q, p);
            add(p, p);
            cswap(p, q, b);
        }
    }
    void scalarbase(Point& p, const std::uint8_t* s) noexcept {
        Point q{kX, kY, kGf1, gf{}};
        M(q[3], kX, kY);
        scalarmult(p, q, s);
    }
    void modL(std::uint8_t* r, std::array<std::int64_t, ::aura::scale::kBits64>& x) noexcept {
        for (int i = ::aura::scale::kSixtyThree; i >= ::aura::scale::kBits32; --i) {
            std::int64_t carry = 0;
            int j = i - ::aura::scale::kBits32;
            for (; j < i - 12; ++j) {
                x[j] +=
                    carry - ::aura::scale::kBits16 * x[i] * kL[j - (i - ::aura::scale::kBits32)];
                carry = (x[j] + ::aura::scale::kOneTwentyEight) >> 8;
                x[j] -= carry * ::aura::scale::kTwoHundredFiftySix;
            }
            x[j] += carry;
            x[i] = 0;
        }
        std::int64_t carry = 0;
        for (int j = 0; j < ::aura::scale::kBits32; ++j) {
            x[j] += carry - (x[31] >> 4) * kL[j];
            carry = x[j] >> 8;
            x[j] &= ::aura::scale::kMaskFF;
        }
        for (int j = 0; j < ::aura::scale::kBits32; ++j)
            x[j] -= carry * kL[j];
        for (int i = 0; i < ::aura::scale::kBits32; ++i) {
            x[i + 1] += x[i] >> 8;
            r[i] = static_cast<std::uint8_t>(x[i] & ::aura::scale::kMaskFF);
        }
    }
    void reduce(std::uint8_t* r) noexcept {
        std::array<std::int64_t, ::aura::scale::kBits64> x{};
        for (int i = 0; i < ::aura::scale::kBits64; ++i)
            x[i] = r[i];
        std::fill(r, r + ::aura::scale::kBits64, std::uint8_t{0});
        modL(r, x);
    }
    bool unpackneg(Point& r, const std::uint8_t* p) noexcept {
        gf t, chk, num, den, den2, den4, den6;
        r[2] = kGf1;
        unpack25519(r[1], p);
        S(num, r[1]);
        M(den, num, kD);
        Z(num, num, r[2]);
        A(den, r[2], den);
        S(den2, den);
        S(den4, den2);
        M(den6, den4, den2);
        M(t, den6, num);
        M(t, t, den);
        pow2523(t, t);
        M(t, t, num);
        M(t, t, den);
        M(t, t, den);
        M(r[0], t, den);
        S(chk, r[0]);
        M(chk, chk, den);
        if (neq25519(chk, num))
            M(r[0], r[0], kI);
        S(chk, r[0]);
        M(chk, chk, den);
        if (neq25519(chk, num))
            return false;
        if (par25519(r[0]) == (p[31] >> 7))
            Z(r[0], kGf0, r[0]);
        M(r[3], r[0], r[1]);
        return true;
    }
    // S < L (little-endian compare), RFC 8032 §5.1.7 step 1.
    bool scalar_canonical(const std::uint8_t* s) noexcept {
        for (int i = ::aura::scale::kThirtyOne; i >= 0; --i) {
            if (s[i] < kL[i])
                return true;
            if (s[i] > kL[i])
                return false;
        }
        return false; // == L
    }
} // namespace

bool ed25519_verify(Bytes sig, Bytes msg, Bytes pk) {
    if (sig.size() != ::aura::scale::kBits64 || pk.size() != ::aura::scale::kBits32)
        return false;
    if (!scalar_canonical(sig.data() + ::aura::scale::kBits32))
        return false;
    Point p{}, q{};
    if (!unpackneg(q, pk.data()))
        return false;
    Sha512 hs;
    hs.update(sig.first(::aura::scale::kBits32));
    hs.update(pk);
    hs.update(msg);
    const auto hd = hs.finish();
    std::array<std::uint8_t, ::aura::scale::kBits64> h{};
    std::copy(hd.begin(), hd.end(), h.begin());
    reduce(h.data());
    scalarmult(p, q, h.data());
    scalarbase(q, sig.data() + ::aura::scale::kBits32);
    add(p, q);
    std::array<std::uint8_t, ::aura::scale::kBits32> t{};
    pack(t.data(), p);
    return ct_equal(t, sig.first(::aura::scale::kBits32));
}

} // namespace aura::crypto

// NOLINTEND(readability-identifier-length, cppcoreguidelines-pro-bounds-constant-array-index,
// cppcoreguidelines-pro-bounds-pointer-arithmetic, bugprone-signed-bitwise,
// bugprone-easily-swappable-parameters)
