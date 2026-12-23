#include "core/scale_constants.hh"
// ed25519_verify.cpp — SHA-512 and ed25519 verification from RFC 8032.
// Field elements are four little-endian limbs. Point addition is the
// complete twisted-Edwards law with a = -1.

#include "compiler/ed25519_verify.hh"

#include <array>
#include <cstring>

namespace aura::crypto {
namespace {

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
    using Wide = unsigned __int128;
#pragma GCC diagnostic pop

    constexpr std::uint64_t rotr64(std::uint64_t value, unsigned bits) {
        return (value >> bits) | (value << (64U - bits));
    }

    struct Sha512 {
        std::array<std::uint64_t, 8> state{0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL,
                                           0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL,
                                           0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL,
                                           0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL};
        std::array<std::uint8_t, ::aura::scale::kOneTwentyEight> block{};
        std::uint64_t bits_hi = 0;
        std::uint64_t bits_lo = 0;
        std::size_t used = 0;
        bool overflow = false;
    };

    void sha512_block(Sha512& hasher, const std::uint8_t block[128]) {
        static constexpr std::uint64_t k[80] = {
            0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL,
            0xe9b5dba58189dbbcULL, 0x3956c25bf348b538ULL, 0x59f111f1b605d019ULL,
            0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL, 0xd807aa98a3030242ULL,
            0x12835b0145706fbeULL, 0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL,
            0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL,
            0xc19bf174cf692694ULL, 0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL,
            0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL, 0x2de92c6f592b0275ULL,
            0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL,
            0x983e5152ee66dfabULL, 0xa831c66d2db43210ULL, 0xb00327c898fb213fULL,
            0xbf597fc7beef0ee4ULL, 0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL,
            0x06ca6351e003826fULL, 0x142929670a0e6e70ULL, 0x27b70a8546d22ffcULL,
            0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL, 0x53380d139d95b3dfULL,
            0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL,
            0x92722c851482353bULL, 0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL,
            0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL, 0xd192e819d6ef5218ULL,
            0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL,
            0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL, 0x2748774cdf8eeb99ULL,
            0x34b0bcb5e19b48a8ULL, 0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL,
            0x5b9cca4f7763e373ULL, 0x682e6ff3d6b2b8a3ULL, 0x748f82ee5defb2fcULL,
            0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
            0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL,
            0xc67178f2e372532bULL, 0xca273eceea26619cULL, 0xd186b8c721c0c207ULL,
            0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL, 0x06f067aa72176fbaULL,
            0x0a637dc5a2c898a6ULL, 0x113f9804bef90daeULL, 0x1b710b35131c471bULL,
            0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL,
            0x431d67c49c100d4cULL, 0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL,
            0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL};
        std::uint64_t word[80];
        for (int index = 0; index < ::aura::scale::kBits16; ++index) {
            const std::size_t offset = static_cast<std::size_t>(index) * 8U;
            std::uint64_t value = 0;
            for (int byte = 0; byte < 8; ++byte) {
                value = (value << 8U) | block[offset + static_cast<std::size_t>(byte)];
            }
            word[index] = value;
        }
        for (int index = ::aura::scale::kBits16; index < ::aura::scale::kEighty; ++index) {
            const std::uint64_t small = rotr64(word[index - 15], 1U) ^
                                        rotr64(word[index - 15], 8U) ^ (word[index - 15] >> 7U);
            const std::uint64_t big = rotr64(word[index - 2], 19U) ^ rotr64(word[index - 2], 61U) ^
                                      (word[index - 2] >> 6U);
            word[index] = word[index - ::aura::scale::kBits16] + small + word[index - 7] + big;
        }
        std::uint64_t a = hasher.state[0];
        std::uint64_t b = hasher.state[1];
        std::uint64_t c = hasher.state[2];
        std::uint64_t d = hasher.state[3];
        std::uint64_t e = hasher.state[4];
        std::uint64_t f = hasher.state[5];
        std::uint64_t g = hasher.state[6];
        std::uint64_t h = hasher.state[7];
        for (int index = 0; index < ::aura::scale::kEighty; ++index) {
            const std::uint64_t s1 = rotr64(e, 14U) ^ rotr64(e, 18U) ^ rotr64(e, 41U);
            const std::uint64_t ch = (e & f) ^ ((~e) & g);
            const std::uint64_t t1 = h + s1 + ch + k[index] + word[index];
            const std::uint64_t s0 = rotr64(a, 28U) ^ rotr64(a, 34U) ^ rotr64(a, 39U);
            const std::uint64_t maj = (a & b) ^ (a & c) ^ (b & c);
            const std::uint64_t t2 = s0 + maj;
            h = g;
            g = f;
            f = e;
            e = d + t1;
            d = c;
            c = b;
            b = a;
            a = t1 + t2;
        }
        hasher.state[0] += a;
        hasher.state[1] += b;
        hasher.state[2] += c;
        hasher.state[3] += d;
        hasher.state[4] += e;
        hasher.state[5] += f;
        hasher.state[6] += g;
        hasher.state[7] += h;
    }

    void sha512_raw(Sha512& hasher, const std::uint8_t* data, std::size_t size) {
        while (size > 0) {
            const std::size_t room = hasher.block.size() - hasher.used;
            const std::size_t take = size < room ? size : room;
            std::memcpy(hasher.block.data() + hasher.used, data, take);
            hasher.used += take;
            data += take;
            size -= take;
            if (hasher.used == hasher.block.size()) {
                sha512_block(hasher, hasher.block.data());
                hasher.used = 0;
            }
        }
    }

    bool sha512_absorb(Sha512& hasher, const std::uint8_t* data, std::size_t size) {
        const std::uint64_t add = static_cast<std::uint64_t>(size) * 8ULL;
        const std::uint64_t lo = hasher.bits_lo + add;
        const std::uint64_t carry = lo < hasher.bits_lo ? 1ULL : 0ULL;
        if (hasher.bits_hi + carry < hasher.bits_hi) {
            hasher.overflow = true;
            return false;
        }
        hasher.bits_lo = lo;
        hasher.bits_hi += carry;
        sha512_raw(hasher, data, size);
        return true;
    }

    void sha512_finish(Sha512& hasher, std::uint8_t out[64]) {
        const std::uint64_t lo = hasher.bits_lo;
        const std::uint64_t hi = hasher.bits_hi;
        const std::uint8_t marker = 0x80U;
        sha512_raw(hasher, &marker, 1);
        const std::uint8_t zero = 0;
        while (hasher.used != 112U)
            sha512_raw(hasher, &zero, 1);
        std::uint8_t length[16];
        for (int index = 0; index < 8; ++index) {
            const unsigned shift = 56U - 8U * static_cast<unsigned>(index);
            length[index] = static_cast<std::uint8_t>((hi >> shift) & 0xffU);
            length[index + 8] = static_cast<std::uint8_t>((lo >> shift) & 0xffU);
        }
        sha512_raw(hasher, length, ::aura::scale::kBits16);
        for (int index = 0; index < 8; ++index) {
            const std::uint64_t word = hasher.state[static_cast<std::size_t>(index)];
            for (int byte = 0; byte < 8; ++byte) {
                const unsigned shift = 56U - 8U * static_cast<unsigned>(byte);
                out[index * 8 + byte] = static_cast<std::uint8_t>((word >> shift) & 0xffU);
            }
        }
    }

    struct Fe {
        std::uint64_t limb[4]{};
    };

    struct Pt {
        Fe x;
        Fe y;
    };

    Fe fe_zero() {
        return Fe{};
    }

    Fe fe_one() {
        Fe out;
        out.limb[0] = 1;
        return out;
    }

    void fe_from_u64(Fe& out, std::uint64_t value) {
        out = Fe{};
        out.limb[0] = value;
    }

    bool fe_is_zero(const Fe& value) {
        return value.limb[0] == 0 && value.limb[1] == 0 && value.limb[2] == 0 && value.limb[3] == 0;
    }

    void fe_p(Fe& out) {
        out.limb[0] = 0xffffffffffffffedULL;
        out.limb[1] = 0xffffffffffffffffULL;
        out.limb[2] = 0xffffffffffffffffULL;
        out.limb[3] = 0x7fffffffffffffffULL;
    }

    int fe_cmp(const Fe& left, const Fe& right) {
        for (int index = 3; index >= 0; --index) {
            if (left.limb[index] < right.limb[index])
                return -1;
            if (left.limb[index] > right.limb[index])
                return 1;
        }
        return 0;
    }

    void fe_add_p(Fe& value) {
        Fe prime;
        fe_p(prime);
        Wide acc = 0;
        for (int index = 0; index < 4; ++index) {
            acc += value.limb[index];
            acc += prime.limb[index];
            value.limb[index] = static_cast<std::uint64_t>(acc);
            acc >>= ::aura::scale::kBits64;
        }
    }

    std::uint64_t sub_limb(std::uint64_t& slot, std::uint64_t amount, std::uint64_t borrow) {
        const std::uint64_t first = slot - amount;
        const std::uint64_t borrow_amount = slot < amount ? 1ULL : 0ULL;
        const std::uint64_t second = first - borrow;
        const std::uint64_t borrow_extra = first < borrow ? 1ULL : 0ULL;
        slot = second;
        return borrow_amount | borrow_extra;
    }

    void fe_sub_p_if_needed(Fe& value) {
        Fe prime;
        fe_p(prime);
        if (fe_cmp(value, prime) < 0)
            return;
        std::uint64_t borrow = 0;
        for (int index = 0; index < 4; ++index)
            borrow = sub_limb(value.limb[index], prime.limb[index], borrow);
    }

    void fe_reduce_256(Fe& out, const std::uint64_t wide[5]) {
        Wide acc = wide[0] + static_cast<Wide>(wide[4]) * 38U;
        std::uint64_t limb[4];
        limb[0] = static_cast<std::uint64_t>(acc);
        acc >>= ::aura::scale::kBits64;
        for (int index = 1; index < 4; ++index) {
            acc += wide[index];
            limb[index] = static_cast<std::uint64_t>(acc);
            acc >>= ::aura::scale::kBits64;
        }
        if (acc != 0) {
            acc = limb[0] + acc * 38U;
            limb[0] = static_cast<std::uint64_t>(acc);
            acc >>= ::aura::scale::kBits64;
            for (int index = 1; index < 4 && acc != 0; ++index) {
                acc += limb[index];
                limb[index] = static_cast<std::uint64_t>(acc);
                acc >>= ::aura::scale::kBits64;
            }
        }
        out.limb[0] = limb[0];
        out.limb[1] = limb[1];
        out.limb[2] = limb[2];
        out.limb[3] = limb[3];
        fe_sub_p_if_needed(out);
        fe_sub_p_if_needed(out);
    }

    void fe_add(Fe& out, const Fe& left, const Fe& right) {
        Wide acc = 0;
        std::uint64_t wide[5]{};
        for (int index = 0; index < 4; ++index) {
            acc += left.limb[index];
            acc += right.limb[index];
            wide[index] = static_cast<std::uint64_t>(acc);
            acc >>= ::aura::scale::kBits64;
        }
        wide[4] = static_cast<std::uint64_t>(acc);
        fe_reduce_256(out, wide);
    }

    void fe_sub(Fe& out, const Fe& left, const Fe& right) {
        Fe value = left;
        std::uint64_t borrow = 0;
        for (int index = 0; index < 4; ++index)
            borrow = sub_limb(value.limb[index], right.limb[index], borrow);
        if (borrow != 0)
            fe_add_p(value);
        fe_sub_p_if_needed(value);
        out = value;
    }

    void fe_neg(Fe& out, const Fe& value) {
        fe_sub(out, fe_zero(), value);
    }

    void fe_mul(Fe& out, const Fe& left, const Fe& right) {
        Wide column[9]{};
        for (int i = 0; i < 4; ++i) {
            for (int j = 0; j < 4; ++j) {
                const Wide prod =
                    static_cast<Wide>(left.limb[i]) * static_cast<Wide>(right.limb[j]);
                column[i + j] += static_cast<std::uint64_t>(prod);
                column[i + j + 1] += static_cast<std::uint64_t>(prod >> ::aura::scale::kBits64);
            }
        }
        std::uint64_t wide[8]{};
        Wide carry = 0;
        for (int index = 0; index < 8; ++index) {
            const Wide sum = column[index] + carry;
            wide[index] = static_cast<std::uint64_t>(sum);
            carry = sum >> ::aura::scale::kBits64;
        }
        Wide acc = 0;
        std::uint64_t folded[5]{};
        for (int index = 0; index < 4; ++index) {
            acc += wide[index];
            acc += static_cast<Wide>(wide[index + 4]) * 38U;
            folded[index] = static_cast<std::uint64_t>(acc);
            acc >>= ::aura::scale::kBits64;
        }
        folded[4] = static_cast<std::uint64_t>(acc);
        fe_reduce_256(out, folded);
    }

    void fe_sqr(Fe& out, const Fe& value) {
        fe_mul(out, value, value);
    }

    bool bit_of(const std::uint8_t bytes[32], int bit) {
        const int index = bit / 8;
        const int shift = bit % 8;
        return ((bytes[index] >> shift) & 1) != 0;
    }

    void fe_pow(Fe& out, const Fe& base, const std::uint8_t exponent[32]) {
        Fe result = fe_one();
        bool started = false;
        for (int bit = ::aura::scale::kMaskFF; bit >= 0; --bit) {
            if (started)
                fe_sqr(result, result);
            if (!bit_of(exponent, bit))
                continue;
            if (!started) {
                result = base;
                started = true;
                continue;
            }
            Fe next;
            fe_mul(next, result, base);
            result = next;
        }
        out = started ? result : fe_one();
    }

    void store_bit(std::uint8_t bytes[32], int bit) {
        bytes[bit / 8] = static_cast<std::uint8_t>(bytes[bit / 8] | (1U << (bit % 8)));
    }

    void sub_small(std::uint8_t bytes[32], unsigned value) {
        unsigned borrow = value;
        for (int index = 0; index < ::aura::scale::kBits32 && borrow != 0; ++index) {
            const unsigned byte = bytes[index];
            if (byte >= borrow) {
                bytes[index] = static_cast<std::uint8_t>(byte - borrow);
                borrow = 0;
            } else {
                bytes[index] = static_cast<std::uint8_t>(256U + byte - borrow);
                borrow = 1;
            }
        }
    }

    void shift_right(std::uint8_t bytes[32], int bits) {
        for (int step = 0; step < bits; ++step) {
            unsigned carry = 0;
            for (int index = ::aura::scale::kThirtyOne; index >= 0; --index) {
                const unsigned byte = bytes[index];
                bytes[index] = static_cast<std::uint8_t>((byte >> 1) | (carry << 7));
                carry = byte & 1U;
            }
        }
    }

    void exponent_minus_2(std::uint8_t out[32]) {
        std::memset(out, 0, ::aura::scale::kBits32);
        store_bit(out, 252);
        sub_small(out, 2);
    }

    void exponent_p_minus_1_over_4(std::uint8_t out[32]) {
        std::memset(out, 0, ::aura::scale::kBits32);
        store_bit(out, ::aura::scale::kMaskFF);
        sub_small(out, ::aura::scale::kTwenty);
        shift_right(out, 2);
    }

    const Fe& curve_d() {
        static const Fe d = [] {
            Fe num;
            fe_from_u64(num, 121665);
            Fe neg;
            fe_neg(neg, num);
            Fe den;
            fe_from_u64(den, 121666);
            std::uint8_t exponent[32]{};
            std::memset(exponent, 0, ::aura::scale::kBits32);
            store_bit(exponent, ::aura::scale::kMaskFF);
            sub_small(exponent, ::aura::scale::kTwentyOne);
            Fe inv;
            fe_pow(inv, den, exponent);
            Fe out;
            fe_mul(out, neg, inv);
            return out;
        }();
        return d;
    }

    const Fe& sqrt_minus_one() {
        static const Fe root = [] {
            Fe two;
            fe_from_u64(two, 2);
            std::uint8_t exponent[32];
            exponent_p_minus_1_over_4(exponent);
            Fe out;
            fe_pow(out, two, exponent);
            return out;
        }();
        return root;
    }

    bool fe_from_bytes(Fe& out, const std::uint8_t in[32], bool mask_top) {
        Fe value;
        for (int index = 0; index < 4; ++index) {
            std::uint64_t limb = 0;
            for (int byte = 7; byte >= 0; --byte) {
                limb = (limb << 8U) | in[index * 8 + byte];
            }
            value.limb[index] = limb;
        }
        if (mask_top)
            value.limb[3] &= 0x7fffffffffffffffULL;
        Fe prime;
        fe_p(prime);
        if (fe_cmp(value, prime) >= 0)
            return false;
        out = value;
        return true;
    }

    int fe_parity(const Fe& value) {
        return static_cast<int>(value.limb[0] & 1ULL);
    }

    bool point_from_y(Pt& out, const std::uint8_t in[32]) {
        const int sign = in[31] >> 7;
        Fe y;
        if (!fe_from_bytes(y, in, true))
            return false;
        Fe y2;
        fe_sqr(y2, y);
        Fe u;
        fe_sub(u, y2, fe_one());
        Fe dy2;
        fe_mul(dy2, curve_d(), y2);
        Fe v;
        fe_add(v, dy2, fe_one());
        std::uint8_t inv_exp[32]{};
        store_bit(inv_exp, ::aura::scale::kMaskFF);
        sub_small(inv_exp, ::aura::scale::kTwentyOne);
        Fe vinv;
        fe_pow(vinv, v, inv_exp);
        Fe x2;
        fe_mul(x2, u, vinv);
        std::uint8_t root_exp[32];
        exponent_minus_2(root_exp);
        Fe x;
        fe_pow(x, x2, root_exp);
        Fe check;
        fe_sqr(check, x);
        if (fe_cmp(check, x2) != 0) {
            Fe twisted;
            fe_mul(twisted, x, sqrt_minus_one());
            x = twisted;
            fe_sqr(check, x);
            if (fe_cmp(check, x2) != 0)
                return false;
        }
        if (fe_is_zero(x) && sign != 0)
            return false;
        if (fe_parity(x) != sign)
            fe_neg(x, x);
        Fe xsq;
        fe_sqr(xsq, x);
        Fe left;
        fe_sub(left, y2, xsq);
        Fe x2y2;
        fe_mul(x2y2, xsq, y2);
        Fe right_d;
        fe_mul(right_d, curve_d(), x2y2);
        Fe right;
        fe_add(right, fe_one(), right_d);
        if (fe_cmp(left, right) != 0)
            return false;
        out.x = x;
        out.y = y;
        return true;
    }

    bool point_eq(const Pt& left, const Pt& right) {
        return fe_cmp(left.x, right.x) == 0 && fe_cmp(left.y, right.y) == 0;
    }

    bool point_is_identity(const Pt& point) {
        return fe_is_zero(point.x) && fe_cmp(point.y, fe_one()) == 0;
    }

    bool point_add(Pt& out, const Pt& left, const Pt& right) {
        Fe x1y2;
        fe_mul(x1y2, left.x, right.y);
        Fe y1x2;
        fe_mul(y1x2, left.y, right.x);
        Fe num_x;
        fe_add(num_x, x1y2, y1x2);
        Fe y1y2;
        fe_mul(y1y2, left.y, right.y);
        Fe x1x2;
        fe_mul(x1x2, left.x, right.x);
        Fe num_y;
        fe_add(num_y, y1y2, x1x2);
        Fe prod;
        fe_mul(prod, x1x2, y1y2);
        Fe dprod;
        fe_mul(dprod, curve_d(), prod);
        Fe den_x;
        fe_add(den_x, fe_one(), dprod);
        Fe den_y;
        fe_sub(den_y, fe_one(), dprod);
        if (fe_is_zero(den_x) || fe_is_zero(den_y))
            return false;
        std::uint8_t inv_exp[32]{};
        store_bit(inv_exp, ::aura::scale::kMaskFF);
        sub_small(inv_exp, ::aura::scale::kTwentyOne);
        Fe inv_x;
        fe_pow(inv_x, den_x, inv_exp);
        Fe inv_y;
        fe_pow(inv_y, den_y, inv_exp);
        fe_mul(out.x, num_x, inv_x);
        fe_mul(out.y, num_y, inv_y);
        return true;
    }

    bool point_double_n(Pt& point, int count) {
        for (int step = 0; step < count; ++step) {
            Pt next;
            if (!point_add(next, point, point))
                return false;
            point = next;
        }
        return true;
    }

    const Pt& base_point() {
        static const Pt base = [] {
            const std::uint8_t encoded[32] = {0x58, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66,
                                              0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66,
                                              0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66,
                                              0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66};
            Pt point;
            point_from_y(point, encoded);
            return point;
        }();
        return base;
    }

    struct Sc {
        std::uint64_t limb[4]{};
    };

    void group_order(std::uint64_t out[4]) {
        out[0] = 0x5812631a5cf5d3edULL;
        out[1] = 0x14def9dea2f79cd6ULL;
        out[2] = 0;
        out[3] = 0x1000000000000000ULL;
    }

    int sc_cmp_l(const std::uint64_t limb[4]) {
        std::uint64_t order[4];
        group_order(order);
        for (int index = 3; index >= 0; --index) {
            if (limb[index] < order[index])
                return -1;
            if (limb[index] > order[index])
                return 1;
        }
        return 0;
    }

    bool sc_sub_l(std::uint64_t limb[5]) {
        std::uint64_t order[4];
        group_order(order);
        if (limb[4] == 0) {
            int cmp = 1;
            for (int index = 3; index >= 0; --index) {
                if (limb[index] < order[index]) {
                    cmp = -1;
                    break;
                }
                if (limb[index] > order[index]) {
                    cmp = 1;
                    break;
                }
                cmp = 0;
            }
            if (cmp < 0)
                return false;
        }
        std::uint64_t borrow = 0;
        for (int index = 0; index < 4; ++index)
            borrow = sub_limb(limb[index], order[index], borrow);
        if (limb[4] < borrow)
            return false;
        limb[4] -= borrow;
        return true;
    }

    bool sc_from_wide(Sc& out, const std::uint8_t hash[64]) {
        std::uint64_t acc[5]{};
        for (int bit = 511; bit >= 0; --bit) {
            std::uint64_t carry = 0;
            for (int index = 0; index < 5; ++index) {
                const Wide shifted = (static_cast<Wide>(acc[index]) << 1) | carry;
                acc[index] = static_cast<std::uint64_t>(shifted);
                carry = static_cast<std::uint64_t>(shifted >> ::aura::scale::kBits64);
            }
            if (carry != 0)
                return false;
            const int isset = (hash[bit / 8] >> (bit % 8)) & 1;
            if (isset != 0)
                acc[0] |= 1ULL;
            while (sc_sub_l(acc)) {
            }
        }
        if (acc[4] != 0)
            return false;
        for (int index = 0; index < 4; ++index)
            out.limb[index] = acc[index];
        return true;
    }

    bool sc_from_bytes(Sc& out, const std::uint8_t in[32]) {
        for (int index = 0; index < 4; ++index) {
            std::uint64_t limb = 0;
            for (int byte = 7; byte >= 0; --byte)
                limb = (limb << 8U) | in[index * 8 + byte];
            out.limb[index] = limb;
        }
        return sc_cmp_l(out.limb) < 0;
    }

    bool scalar_bit(const Sc& scalar, int bit) {
        const int index = bit / ::aura::scale::kBits64;
        const int shift = bit % ::aura::scale::kBits64;
        if (index < 0 || index > 3)
            return false;
        return ((scalar.limb[index] >> shift) & 1ULL) != 0;
    }

    bool point_mul(Pt& out, const Pt& base, const Sc& scalar) {
        Pt result;
        result.x = fe_zero();
        result.y = fe_one();
        for (int bit = 252; bit >= 0; --bit) {
            Pt doubled;
            if (!point_add(doubled, result, result))
                return false;
            result = doubled;
            if (!scalar_bit(scalar, bit))
                continue;
            Pt added;
            if (!point_add(added, result, base))
                return false;
            result = added;
        }
        out = result;
        return true;
    }

} // namespace

bool sha512(const std::uint8_t* data, std::size_t size, std::uint8_t out[64]) {
    if (out == nullptr || (data == nullptr && size != 0))
        return false;
    Sha512 hasher;
    if (!sha512_absorb(hasher, data, size) || hasher.overflow)
        return false;
    sha512_finish(hasher, out);
    return true;
}

bool ed25519_verify(const std::uint8_t* message, std::size_t size, const std::uint8_t signature[64],
                    const std::uint8_t public_key[32]) {
    if (signature == nullptr || public_key == nullptr || (message == nullptr && size != 0))
        return false;
    Sc scalar_s;
    if (!sc_from_bytes(scalar_s, signature + ::aura::scale::kBits32))
        return false;
    Pt public_point;
    Pt r_point;
    if (!point_from_y(public_point, public_key) || !point_from_y(r_point, signature))
        return false;
    if (point_is_identity(public_point))
        return false;
    Pt cleared = public_point;
    if (!point_double_n(cleared, 3) || point_is_identity(cleared))
        return false;
    std::array<std::uint8_t, ::aura::scale::kBits64> digest{};
    {
        Sha512 hasher;
        if (!sha512_absorb(hasher, signature, ::aura::scale::kBits32) ||
            !sha512_absorb(hasher, public_key, ::aura::scale::kBits32))
            return false;
        if (size != 0 && !sha512_absorb(hasher, message, size))
            return false;
        if (hasher.overflow)
            return false;
        sha512_finish(hasher, digest.data());
    }
    Sc challenge;
    if (!sc_from_wide(challenge, digest.data()))
        return false;
    Pt left;
    Pt right_term;
    if (!point_mul(left, base_point(), scalar_s) || !point_mul(right_term, public_point, challenge))
        return false;
    Pt right;
    if (!point_add(right, r_point, right_term))
        return false;
    return point_eq(left, right);
}

} // namespace aura::crypto
