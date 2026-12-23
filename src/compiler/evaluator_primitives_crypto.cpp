// evaluator_primitives_crypto.cpp — Issue #5701: std/crypto host prims.
//
// Thin bindings over src/core/crypto.{hh,cpp} (pure C++26). Inputs are
// bytes (std/bytes) or strings (their UTF-8); digests, MACs and keys are
// bytes. Installed by (require "std/crypto"); no effect needed except
// crypto:random-bytes, which reads getrandom(2) and needs none either.

module;
#include "core/scale_constants.hh"

#include "primitives_detail.h"
#include "core/crypto.hh"

#include <cstring>

module aura.compiler.evaluator;

import std;
import aura.compiler.value;

namespace aura::compiler::primitives_detail {

using EvalValue = types::EvalValue;
using types::as_int;
using types::as_string_idx;
using types::as_symbol_idx;
using types::is_int;
using types::is_string;
using types::is_symbol;
using types::make_bool;
using types::make_string;

namespace {
    // Streaming context layout inside a bytes value: magic, algorithm, state.
    constexpr std::uint32_t kCtxMagic = 0x41435458; // "ACTX"
    enum class Alg : std::uint8_t { Sha1 = 1, Sha256 = 2, Sha512 = 3 };
    struct CtxHeader {
        std::uint32_t magic;
        Alg alg;
    };
    template <class H> constexpr std::size_t ctx_size() {
        return sizeof(CtxHeader) + sizeof(H);
    }
    std::span<const std::uint8_t> octets(const std::string& s) {
        return {reinterpret_cast<const std::uint8_t*>(s.data()), s.size()};
    }
} // namespace

void RegSplitParts::register_crypto_primitives(Evaluator& ev) {
    auto err = [&ev](std::string msg) -> EvalValue {
        return make_primitive_error(ev.string_heap_, ev.error_values_, std::move(msg),
                                    ev.primitive_error_counter_ptr());
    };
    // bytes or string -> octets.
    auto data_of = [&ev](const EvalValue& v, std::string& out) -> bool {
        if (is_string(v)) {
            out = ev.copy_string_heap_at(static_cast<std::size_t>(as_string_idx(v)));
            return true;
        }
        return RegSplitParts::bytes_copy_out(ev, v, out);
    };
    auto to_bytes = [&ev](std::span<const std::uint8_t> d) -> EvalValue {
        return RegSplitParts::bytes_mint_copy(ev, d.data(), d.size());
    };
    auto name_of = [&ev](const EvalValue& v) -> std::string {
        if (is_symbol(v)) {
            const auto st = ev.symbol_table();
            const auto i = static_cast<std::size_t>(as_symbol_idx(v));
            return i < st.size() ? st[i] : std::string{};
        }
        if (is_string(v))
            return ev.copy_string_heap_at(static_cast<std::size_t>(as_string_idx(v)));
        return {};
    };

    // (crypto:sha1 data) (crypto:sha256 data) (crypto:sha512 data) → bytes
    auto one_shot = [&](const char* name, std::vector<std::uint8_t> (*fn)(crypto::Bytes)) {
        ev.defer_std_host_prim(
            name, [err, data_of, to_bytes, name, fn](const auto& a) -> EvalValue {
                std::string d;
                if (a.empty() || !data_of(a[0], d))
                    return err(std::format("{}: expected bytes or a string", name));
                return to_bytes(fn(octets(d)));
            });
    };
    one_shot("crypto:sha1", &crypto::sha1);
    one_shot("crypto:sha256", &crypto::sha256);
    one_shot("crypto:sha512", &crypto::sha512);

    // (crypto:hash-init 'sha256) → context (bytes); update! mutates it;
    // final returns the digest and leaves the context spent (re-init).
    ev.defer_std_host_prim(
        "crypto:hash-init", [err, name_of, to_bytes](const auto& a) -> EvalValue {
            const auto alg = a.empty() ? std::string("sha256") : name_of(a[0]);
            std::vector<std::uint8_t> buf;
            auto build = [&]<class H>(Alg tag) {
                buf.resize(ctx_size<H>());
                const CtxHeader h{kCtxMagic, tag};
                const H s{};
                std::memcpy(buf.data(), &h, sizeof h);
                std::memcpy(buf.data() + sizeof h, &s, sizeof s);
            };
            if (alg == "sha1")
                build.template operator()<crypto::Sha1>(Alg::Sha1);
            else if (alg == "sha256")
                build.template operator()<crypto::Sha256>(Alg::Sha256);
            else if (alg == "sha512")
                build.template operator()<crypto::Sha512>(Alg::Sha512);
            else
                return err("crypto:hash-init: algorithm must be sha1, sha256 or sha512");
            return to_bytes(buf);
        });

    // Step a context: copy out, absorb (and maybe finish), store back.
    auto step = [&ev, err, data_of, to_bytes](const auto& a, bool finish,
                                              const char* who) -> EvalValue {
        std::string ctx;
        if (a.empty() || !RegSplitParts::bytes_copy_out(ev, a[0], ctx) ||
            ctx.size() < sizeof(CtxHeader))
            return err(std::format("{}: expected a crypto:hash-init context", who));
        CtxHeader h{};
        std::memcpy(&h, ctx.data(), sizeof h);
        std::string d;
        if (!finish && (a.size() < 2 || !data_of(a[1], d)))
            return err(std::format("{}: expected (ctx data) with bytes or a string", who));
        auto run = [&]<class H>() -> EvalValue {
            if (ctx.size() != ctx_size<H>())
                return err(std::format("{}: expected a crypto:hash-init context", who));
            H s;
            std::memcpy(&s, ctx.data() + sizeof h, sizeof s);
            EvalValue out = types::make_void();
            if (finish) {
                const auto dg = s.finish();
                out = to_bytes(dg);
                s = H{};
            } else {
                s.update(octets(d));
            }
            std::memcpy(ctx.data() + sizeof h, &s, sizeof s);
            if (!RegSplitParts::bytes_store(
                    ev, a[0], 0, reinterpret_cast<const unsigned char*>(ctx.data()), ctx.size()))
                return err(std::format("{}: context is not writable", who));
            return out;
        };
        if (h.magic != kCtxMagic)
            return err(std::format("{}: expected a crypto:hash-init context", who));
        switch (h.alg) {
            case Alg::Sha1:
                return run.template operator()<crypto::Sha1>();
            case Alg::Sha256:
                return run.template operator()<crypto::Sha256>();
            case Alg::Sha512:
                return run.template operator()<crypto::Sha512>();
        }
        return err(std::format("{}: expected a crypto:hash-init context", who));
    };
    ev.defer_std_host_prim("crypto:hash-update!", [step](const auto& a) -> EvalValue {
        return step(a, false, "crypto:hash-update!");
    });
    ev.defer_std_host_prim("crypto:hash-final", [step](const auto& a) -> EvalValue {
        return step(a, true, "crypto:hash-final");
    });

    // (crypto:hmac 'sha256|'sha512 key msg) → bytes
    ev.defer_std_host_prim(
        "crypto:hmac", [err, data_of, to_bytes, name_of](const auto& a) -> EvalValue {
            std::string k, m;
            if (a.size() < 3 || !data_of(a[1], k) || !data_of(a[2], m))
                return err("crypto:hmac: expected (crypto:hmac 'sha256|'sha512 key msg)");
            const auto alg = name_of(a[0]);
            if (alg != "sha256" && alg != "sha512")
                return err("crypto:hmac: algorithm must be sha256 or sha512");
            return to_bytes(
                crypto::hmac(alg == "sha256" ? crypto::Hash::Sha256 : crypto::Hash::Sha512,
                             octets(k), octets(m)));
        });

    // (crypto:pbkdf2-sha256 password salt iterations length) → bytes
    ev.defer_std_host_prim(
        "crypto:pbkdf2-sha256", [err, data_of, to_bytes](const auto& a) -> EvalValue {
            std::string p, s;
            if (a.size() < 4 || !data_of(a[0], p) || !data_of(a[1], s) || !is_int(a[2]) ||
                !is_int(a[3]))
                return err("crypto:pbkdf2-sha256: expected (password salt iterations length)");
            const auto it = as_int(a[2]);
            const auto len = as_int(a[3]);
            if (it < 1 || it > ::aura::scale::kOneHundredMillion || len < 1 ||
                len > (1 << ::aura::scale::kTwenty))
                return err("crypto:pbkdf2-sha256: iterations in [1, 1e8], length in [1, 2^20]");
            return to_bytes(crypto::pbkdf2_sha256(octets(p), octets(s),
                                                  static_cast<std::uint32_t>(it),
                                                  static_cast<std::size_t>(len)));
        });

    // (crypto:hkdf-sha256 ikm salt info length) → bytes
    ev.defer_std_host_prim(
        "crypto:hkdf-sha256", [err, data_of, to_bytes](const auto& a) -> EvalValue {
            std::string ikm, salt, info;
            if (a.size() < 4 || !data_of(a[0], ikm) || !data_of(a[1], salt) ||
                !data_of(a[2], info) || !is_int(a[3]))
                return err("crypto:hkdf-sha256: expected (ikm salt info length)");
            const auto len = as_int(a[3]);
            if (len < 1 || len > ::aura::scale::kMaskFF * ::aura::scale::kBits32)
                return err("crypto:hkdf-sha256: length must be in [1, 8160]");
            return to_bytes(crypto::hkdf_sha256(octets(ikm), octets(salt), octets(info),
                                                static_cast<std::size_t>(len)));
        });

    // (crypto:ed25519-verify signature message public-key) → bool
    ev.defer_std_host_prim("crypto:ed25519-verify", [err, data_of](const auto& a) -> EvalValue {
        std::string sig, msg, pk;
        if (a.size() < 3 || !data_of(a[0], sig) || !data_of(a[1], msg) || !data_of(a[2], pk))
            return err("crypto:ed25519-verify: expected (signature message public-key)");
        return make_bool(crypto::ed25519_verify(octets(sig), octets(msg), octets(pk)));
    });

    // (crypto:random-bytes n) → n CSPRNG bytes (getrandom(2))
    ev.defer_std_host_prim("crypto:random-bytes", [err, to_bytes](const auto& a) -> EvalValue {
        if (a.empty() || !is_int(a[0]) || as_int(a[0]) < 0 ||
            as_int(a[0]) > (1 << ::aura::scale::kTwenty))
            return err("crypto:random-bytes: n must be in [0, 2^20]");
        std::vector<std::uint8_t> buf(static_cast<std::size_t>(as_int(a[0])));
        if (!crypto::random_bytes(buf))
            return err("crypto:random-bytes: getrandom failed");
        return to_bytes(buf);
    });

    // (crypto:equal? a b) → bool, constant time in the contents
    ev.defer_std_host_prim("crypto:equal?", [err, data_of](const auto& a) -> EvalValue {
        std::string x, y;
        if (a.size() < 2 || !data_of(a[0], x) || !data_of(a[1], y))
            return err("crypto:equal?: expected two bytes or strings");
        return make_bool(crypto::ct_equal(octets(x), octets(y)));
    });

    // (crypto:bytes->hex b) → lowercase hex string; (crypto:hex->bytes s) → bytes
    ev.defer_std_host_prim("crypto:bytes->hex", [&ev, err, data_of](const auto& a) -> EvalValue {
        std::string d;
        if (a.empty() || !data_of(a[0], d))
            return err("crypto:bytes->hex: expected bytes or a string");
        static constexpr char kHex[] = "0123456789abcdef";
        std::string out;
        out.reserve(d.size() * 2);
        for (const unsigned char c : d) {
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 15]);
        }
        return make_string(ev.string_heap_mut().mint(std::move(out)));
    });
    ev.defer_std_host_prim("crypto:hex->bytes", [&ev, err, to_bytes](const auto& a) -> EvalValue {
        if (a.empty() || !is_string(a[0]))
            return err("crypto:hex->bytes: expected a hex string");
        const auto s = ev.copy_string_heap_at(static_cast<std::size_t>(as_string_idx(a[0])));
        if (s.size() % 2 != 0)
            return err("crypto:hex->bytes: odd number of hex digits");
        auto nib = [](char c) -> int {
            if (c >= '0' && c <= '9')
                return c - '0';
            if (c >= 'a' && c <= 'f')
                return c - 'a' + 10;
            if (c >= 'A' && c <= 'F')
                return c - 'A' + 10;
            return -1;
        };
        std::vector<std::uint8_t> out(s.size() / 2);
        for (std::size_t i = 0; i < out.size(); ++i) {
            const int hi = nib(s[2 * i]), lo = nib(s[2 * i + 1]);
            if (hi < 0 || lo < 0)
                return err(std::format("crypto:hex->bytes: bad hex digit at {}", 2 * i));
            out[i] = static_cast<std::uint8_t>(hi * ::aura::scale::kBits16 + lo);
        }
        return to_bytes(out);
    });
}

} // namespace aura::compiler::primitives_detail
