// test_crypto_vectors.cpp — Issue #5701: src/core/crypto against published
// vectors: FIPS 180-4 examples (SHA-1/256/512), RFC 4231 (HMAC), RFC 7914 §11
// (PBKDF2-HMAC-SHA256), RFC 5869 (HKDF-SHA256), RFC 8032 §7.1 (Ed25519).
// Also streaming == one-shot at every split, Ed25519 rejections, and a
// SHA-256 throughput line (reference: >= 200 MB/s at -O2).

#include "core/crypto.hh"

#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

using namespace aura::crypto;

namespace {
int g_fail = 0;

std::string hex(std::span<const std::uint8_t> v) {
    static constexpr char k[] = "0123456789abcdef";
    std::string s;
    for (auto c : v) {
        s.push_back(k[c >> 4]);
        s.push_back(k[c & 15]);
    }
    return s;
}
std::vector<std::uint8_t> unhex(std::string_view h) {
    std::vector<std::uint8_t> v;
    auto nib = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
    for (std::size_t i = 0; i + 1 < h.size(); i += 2)
        v.push_back(static_cast<std::uint8_t>(nib(h[i]) * 16 + nib(h[i + 1])));
    return v;
}
Bytes B(std::string_view s) {
    return {reinterpret_cast<const std::uint8_t*>(s.data()), s.size()};
}
void eq(const char* name, const std::string& got, std::string_view want) {
    if (got != want) {
        std::printf("FAIL %s\n  got  %s\n  want %.*s\n", name, got.c_str(),
                    static_cast<int>(want.size()), want.data());
        ++g_fail;
    }
}
void check(const char* name, bool ok) {
    if (!ok) {
        std::printf("FAIL %s\n", name);
        ++g_fail;
    }
}
} // namespace

int main() {
    // FIPS 180-4 / NIST examples.
    const std::string m448 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    const std::string m896 = "abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmno"
                             "ijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu";
    eq("sha1 abc", hex(sha1(B("abc"))), "a9993e364706816aba3e25717850c26c9cd0d89d");
    eq("sha1 448", hex(sha1(B(m448))), "84983e441c3bd26ebaae4aa1f95129e5e54670f1");
    eq("sha256 empty", hex(sha256(B(""))),
       "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    eq("sha256 abc", hex(sha256(B("abc"))),
       "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    eq("sha256 448", hex(sha256(B(m448))),
       "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    const std::string million(1'000'000, 'a');
    eq("sha256 1M a", hex(sha256(B(million))),
       "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
    eq("sha512 empty", hex(sha512(B(""))),
       "cf83e1357eefb8bdf1542850d66d8007d620e4050b5715dc83f4a921d36ce9ce47d0d13c5d85f2b0ff8318d2"
       "877eec2f63b931bd47417a81a538327af927da3e");
    eq("sha512 abc", hex(sha512(B("abc"))),
       "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a2192992a274fc1a836ba3c23"
       "a3feebbd454d4423643ce80e2a9ac94fa54ca49f");
    eq("sha512 896", hex(sha512(B(m896))),
       "8e959b75dae313da8cf4f72814fc143f8f7779c6eb9f7fa17299aeadb6889018501d289e4900f7e4331b99de"
       "c4b5433ac7d329eeb6dd26545e96e55b874be909");

    // Streaming at every split point equals one-shot (block boundaries).
    {
        std::string msg;
        for (int i = 0; i < 300; ++i)
            msg.push_back(static_cast<char>(i * 7));
        const auto d1 = sha1(B(msg)), d256 = sha256(B(msg)), d512 = sha512(B(msg));
        bool ok = true;
        for (std::size_t cut = 0; cut <= msg.size(); ++cut) {
            Sha1 a;
            Sha256 b;
            Sha512 c;
            a.update(B(msg).first(cut));
            a.update(B(msg).subspan(cut));
            b.update(B(msg).first(cut));
            b.update(B(msg).subspan(cut));
            c.update(B(msg).first(cut));
            c.update(B(msg).subspan(cut));
            const auto x = a.finish();
            const auto y = b.finish();
            const auto z = c.finish();
            ok = ok && hex(x) == hex(d1) && hex(y) == hex(d256) && hex(z) == hex(d512);
        }
        check("streaming splits", ok);
    }

    // RFC 4231 test cases 1, 2, 3, 6.
    const auto k20 = std::vector<std::uint8_t>(20, 0x0b);
    eq("hmac256 tc1", hex(hmac(Hash::Sha256, k20, B("Hi There"))),
       "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7");
    eq("hmac512 tc1", hex(hmac(Hash::Sha512, k20, B("Hi There"))),
       "87aa7cdea5ef619d4ff0b4241a1d6cb02379f4e2ce4ec2787ad0b30545e17cdedaa833b7d6b8a702038b274e"
       "aea3f4e4be9d914eeb61f1702e696c203a126854");
    eq("hmac256 tc2", hex(hmac(Hash::Sha256, B("Jefe"), B("what do ya want for nothing?"))),
       "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
    eq("hmac512 tc2", hex(hmac(Hash::Sha512, B("Jefe"), B("what do ya want for nothing?"))),
       "164b7a7bfcf819e2e395fbe73b56e0a387bd64222e831fd610270cd7ea2505549758bf75c05a994a6d034f65"
       "f8f0e6fdcaeab1a34d4a6b4b636e070a38bce737");
    const auto kaa = std::vector<std::uint8_t>(20, 0xaa);
    const auto ddd = std::vector<std::uint8_t>(50, 0xdd);
    eq("hmac256 tc3", hex(hmac(Hash::Sha256, kaa, ddd)),
       "773ea91e36800e46854db8ebd09181a72959098b3ef8c122d9635514ced565fe");
    eq("hmac512 tc3", hex(hmac(Hash::Sha512, kaa, ddd)),
       "fa73b0089d56a284efb0f0756c890be9b1b5dbdd8ee81a3655f83e33b2279d39bf3e848279a722c806b485a4"
       "7e67c807b946a337bee8942674278859e13292fb");
    const auto k131 = std::vector<std::uint8_t>(131, 0xaa);
    const auto tc6 = B("Test Using Larger Than Block-Size Key - Hash Key First");
    eq("hmac256 tc6", hex(hmac(Hash::Sha256, k131, tc6)),
       "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54");
    eq("hmac512 tc6", hex(hmac(Hash::Sha512, k131, tc6)),
       "80b24263c7c1a3ebb71493c1dd7be8b49b46d1f41b4aeec1121b013783f8f3526b56d037e05f2598bd0fd221"
       "5d6a1e5295e64f73f63f0aec8b915a985d786598");

    // RFC 7914 §11 PBKDF2-HMAC-SHA256.
    eq("pbkdf2 passwd", hex(pbkdf2_sha256(B("passwd"), B("salt"), 1, 64)),
       "55ac046e56e3089fec1691c22544b605f94185216dde0465e68b9d57c20dacbc49ca9cccf179b645991664b3"
       "9d77ef317c71b845b1e30bd509112041d3a19783");
    eq("pbkdf2 NaCl 80000", hex(pbkdf2_sha256(B("Password"), B("NaCl"), 80000, 64)),
       "4ddcd8f60b98be21830cee5ef22701f9641a4418d04c0414aeff08876b34ab56a1d425a1225833549adb841b"
       "51c9b3176a272bdebba1d078478f62b397f33c8d");

    // RFC 5869 test cases 1-3.
    eq("hkdf tc1",
       hex(hkdf_sha256(std::vector<std::uint8_t>(22, 0x0b), unhex("000102030405060708090a0b0c"),
                       unhex("f0f1f2f3f4f5f6f7f8f9"), 42)),
       "3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf34007208d5b887185865");
    {
        std::vector<std::uint8_t> ikm, salt, info;
        for (int i = 0x00; i < 0x50; ++i)
            ikm.push_back(static_cast<std::uint8_t>(i));
        for (int i = 0x60; i < 0xb0; ++i)
            salt.push_back(static_cast<std::uint8_t>(i));
        for (int i = 0xb0; i < 0x100; ++i)
            info.push_back(static_cast<std::uint8_t>(i));
        eq("hkdf tc2", hex(hkdf_sha256(ikm, salt, info, 82)),
           "b11e398dc80327a1c8e7f78c596a49344f012eda2d4efad8a050cc4c19afa97c59045a99cac7827271cb41"
           "c65e590e09da3275600c2f09b8367793a9aca3db71cc30c58179ec3e87c14c01d5c1f3434f1d87");
    }
    eq("hkdf tc3", hex(hkdf_sha256(std::vector<std::uint8_t>(22, 0x0b), {}, {}, 42)),
       "8da4e775a563c18f715f802a063c5a31b8a11f5c5ee1879ec3454e5f3c738d2d9d201395faa4b61a96c8");
    check("hkdf too long", hkdf_sha256(B("k"), {}, {}, 255 * 32 + 1).empty());

    // RFC 8032 §7.1 tests 1-3, plus a 1000-byte message.
    struct Ed {
        const char* pk;
        const char* msg;
        const char* sig;
    };
    const Ed eds[] = {
        {"d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a", "",
         "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065224901555fb8821590a33bacc61e3970"
         "1cf9b46bd25bf5f0595bbe24655141438e7a100b"},
        {"3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c", "72",
         "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da085ac1e43e15996e458f3613"
         "d0f11d8c387b2eaeb4302aeeb00d291612bb0c00"},
        {"fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025", "af82",
         "6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac18ff9b538d16f290ae67f760"
         "984dc6594a7c15e9716ed28dc027beceea1ec40a"},
    };
    for (const auto& e : eds) {
        auto pk = unhex(e.pk), msg = unhex(e.msg), sig = unhex(e.sig);
        check("ed25519 valid", ed25519_verify(sig, msg, pk));
        auto bad_msg = msg;
        bad_msg.push_back(0);
        check("ed25519 longer message rejected", !ed25519_verify(sig, bad_msg, pk));
        auto bad_sig = sig;
        bad_sig[5] ^= 0x40;
        check("ed25519 flipped R rejected", !ed25519_verify(bad_sig, msg, pk));
        // S + L is the same point but non-canonical: must be rejected.
        auto big = sig;
        static constexpr std::uint8_t kL[32] = {0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58,
                                                0xd6, 0x9c, 0xf7, 0xa2, 0xde, 0xf9, 0xde, 0x14,
                                                0,    0,    0,    0,    0,    0,    0,    0,
                                                0,    0,    0,    0,    0,    0,    0,    0x10};
        unsigned carry = 0;
        for (int i = 0; i < 32; ++i) {
            const unsigned s = big[32 + i] + kL[i] + carry;
            big[32 + i] = static_cast<std::uint8_t>(s);
            carry = s >> 8;
        }
        check("ed25519 S+L rejected", !ed25519_verify(big, msg, pk));
        check("ed25519 short sig rejected",
              !ed25519_verify(std::span(sig).first(63), msg, pk));
    }
    {
        std::vector<std::uint8_t> msg;
        for (int i = 0; i < 1000; ++i)
            msg.push_back(static_cast<std::uint8_t>(i % 251));
        check("ed25519 1000-byte message",
              ed25519_verify(unhex("c64077ae8a59324fa67cdb4a92e0d82e976950f48e89ca459c6e079c54fe0e7ef"
                                   "12304bd48a8087beb6e3f3c4bbad4bf5eafe800f9c25c2917fe2530fe56d509"),
                             msg,
                             unhex("08aac9e1ba313a0274a1e15fa258ad3b7328ddea4f24f6eda088805e7abfe291")));
    }

    check("ct_equal same", ct_equal(B("abc"), B("abc")));
    check("ct_equal differ", !ct_equal(B("abc"), B("abd")));
    check("ct_equal length", !ct_equal(B("abc"), B("ab")));
    {
        std::vector<std::uint8_t> a(64), b(64);
        check("random_bytes", random_bytes(a) && random_bytes(b) && a != b);
    }

    // Throughput (reference, printed): 64 MiB through SHA-256.
    {
        std::vector<std::uint8_t> buf(1 << 20, 0x5a);
        Sha256 s;
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < 64; ++i)
            s.update(buf);
        const auto d = s.finish();
        const double secs =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        std::printf("sha256 throughput: %.0f MB/s (digest %02x..)\n", 64.0 * 1.048576 / secs, d[0]);
    }

    if (g_fail != 0) {
        std::printf("%d failure(s)\n", g_fail);
        return 1;
    }
    std::printf("crypto vectors: all passed\n");
    return 0;
}
