// evaluator_primitives_bytes.cpp — Issue #5711: the bytes type (std/bytes).
//
// A bytes value is a native U8 view (#4556) over an owner block. The owner
// is a native handle tagged "aura:bytes" whose finalizer frees the block, so
// file-mode / tree-walker reclaim frees it once no view of it is reachable
// (a reachable view keeps its owner, mark_live_view_owners). A slice is one
// more view of the same owner: no copy, and the block never moves, so a
// bytes value is pinned and c-view / aura_ext can take its address as is.
//
// The surface is installed by (require "std/bytes"): no effect is needed,
// and the names stay out of the core public budget like std/ffi's c-*.
module;
#include "core/scale_constants.hh"
#include "primitives_detail.h"
#include "compiler/value_tags.h"
#include "ffi_addr.hh" // void_from_fn
#include "utf8_scalar.hh"
#include <cstdlib>
#include <cstring>
module aura.compiler.evaluator;
import std;
import aura.compiler.value;
import aura.core.lifetime_pin; // note_ffi_opaque_create_exempt (#3291)
extern "C" void aura_bytes_block_free(void* p) {
    std::free(p);
}
namespace aura::compiler::primitives_detail {
using EvalValue = types::EvalValue;
using PrimRegistrar = std::function_ref<void(std::string, PrimFn)>;
using types::as_float;
using types::as_int;
using types::as_pair_idx;
using types::as_string_idx;
using types::as_symbol_idx;
using types::as_vector_idx;
using types::is_float;
using types::is_int;
using types::is_opaque;
using types::is_pair;
using types::is_string;
using types::is_symbol;
using types::is_vector;
using types::make_bool;
using types::make_float;
using types::make_int;
using types::make_pair;
using types::make_string;
using types::make_vector;
using types::make_void;
namespace {
    using ViewKind = FFIRuntime::ViewKind;
    using NativeView = FFIRuntime::NativeView;
    constexpr std::string_view kBytesTag = "aura:bytes";
    constexpr std::string_view kBuilderTag = "aura:string-builder";
    struct StringBuilderState {
        std::string data;
    };
    void aura_string_builder_free(void* p) {
        delete static_cast<StringBuilderState*>(p);
    }
    // A bytes value never exceeds this; it keeps size arithmetic in range.
    constexpr std::int64_t kBytesMax = std::int64_t{1} << 40;
    enum class Scalar : std::uint8_t { U8, I8, U16, I16, U32, I32, U64, I64, F32, F64 };
    struct Kind {
        Scalar s = Scalar::U8;
        bool big = false;
    };
    [[nodiscard]] std::size_t scalar_width(Scalar s) noexcept {
        switch (s) {
            case Scalar::U8:
            case Scalar::I8:
                return 1;
            case Scalar::U16:
            case Scalar::I16:
                return 2;
            case Scalar::U32:
            case Scalar::I32:
            case Scalar::F32:
                return 4;
            case Scalar::U64:
            case Scalar::I64:
            case Scalar::F64:
                return 8;
        }
        return 1;
    }
    // u8 i8 u16le u16be i16le ... f64be.
    [[nodiscard]] bool parse_kind(std::string_view name, Kind& out) noexcept {
        static constexpr std::array<std::pair<std::string_view, Scalar>, 10> kBase{{
            {"u8", Scalar::U8},
            {"i8", Scalar::I8},
            {"u16", Scalar::U16},
            {"i16", Scalar::I16},
            {"u32", Scalar::U32},
            {"i32", Scalar::I32},
            {"u64", Scalar::U64},
            {"i64", Scalar::I64},
            {"f32", Scalar::F32},
            {"f64", Scalar::F64},
        }};
        for (const auto& [base, s] : kBase) {
            if (!name.starts_with(base))
                continue;
            const auto rest = name.substr(base.size());
            if (scalar_width(s) == 1) {
                if (!rest.empty())
                    return false;
                out = Kind{s, false};
                return true;
            }
            if (rest == "le" || rest == "be") {
                out = Kind{s, rest == "be"};
                return true;
            }
            return false;
        }
        return false;
    }
    // Bytes in native order <-> wire order.
    void order(unsigned char* p, std::size_t w, bool big) noexcept {
        if (big != (std::endian::native == std::endian::big))
            std::reverse(p, p + w);
    }
} // namespace
namespace {
    // Live bytes view -> first byte and length. Caller holds the alloc lock.
    [[nodiscard]] bool resolve_bytes(FFIRuntime& rt, const std::vector<void*>& oh,
                                     const EvalValue& v, unsigned char*& base, std::size_t& len,
                                     NativeView* meta) {
        if (!is_opaque(v))
            return false;
        char* b = nullptr;
        NativeView m;
        if (!rt.resolve_native_view(oh, types::as_opaque_idx(v), b, m) || m.kind != ViewKind::U8)
            return false;
        const auto owner_packed =
            types::pack_opaque_index(static_cast<std::uint32_t>(m.owner), m.owner_gen);
        void* ptr = nullptr;
        if (!rt.live_tagged_handle(oh, owner_packed, kBytesTag, ptr))
            return false;
        base = reinterpret_cast<unsigned char*>(b);
        len = m.count;
        if (meta != nullptr)
            *meta = m;
        return true;
    }
    // Mint a view slot onto owner. Caller holds the alloc lock.
    [[nodiscard]] EvalValue mint_bytes_view(FFIRuntime& rt, std::vector<void*>& oh,
                                            std::size_t owner, std::uint32_t owner_gen,
                                            std::size_t off, std::size_t count) {
        void* view_ptr = static_cast<char*>(oh[owner]) + off;
        auto vpacked = rt.mint_opaque_slot(oh, view_ptr);
        if (vpacked == ~std::uint64_t{0}) {
            const auto slot = static_cast<std::uint32_t>(oh.size());
            oh.push_back(view_ptr);
            rt.note_appended_opaque(oh);
            vpacked = types::pack_opaque_index(slot, 0);
        }
        // Issue #3022 / #3291: GENERAL_OBJECT_PIN_EXEMPT: external-native-addr
        // (the view addresses a malloc block, never an arena object).
        aura::core::lifetime::note_ffi_opaque_create_exempt("external-native-addr");
        rt.add_native_view(types::opaque_slot_index(vpacked),
                           NativeView{owner, off, count, ViewKind::U8, owner_gen});
        return types::make_opaque(vpacked);
    }
    // A new zeroed owner block of n bytes and its full view. Caller holds
    // the alloc lock. data_out stays null when out of memory.
    [[nodiscard]] EvalValue mint_bytes_block(FFIRuntime& rt, std::vector<void*>& oh, std::size_t n,
                                             unsigned char*& data_out) {
        data_out = nullptr;
        auto* block = static_cast<unsigned char*>(std::calloc(n == 0 ? 1 : n, 1));
        if (block == nullptr)
            return make_void();
        auto hpacked = rt.mint_opaque_slot(oh, block);
        if (hpacked == ~std::uint64_t{0}) {
            const auto slot = static_cast<std::uint32_t>(oh.size());
            oh.push_back(block);
            rt.note_appended_opaque(oh);
            hpacked = types::pack_opaque_index(slot, 0);
        }
        aura::core::lifetime::note_ffi_opaque_create_exempt("external-native-addr");
        const auto hslot = types::opaque_slot_index(hpacked);
        rt.add_native_handle(hslot, aura::compiler::void_from_fn(&aura_bytes_block_free),
                             std::string(kBytesTag));
        data_out = block;
        return mint_bytes_view(rt, oh, hslot, types::opaque_generation_of(hpacked), 0, n);
    }
} // namespace
EvalValue RegSplitParts::bytes_mint_copy(Evaluator& ev, const unsigned char* p, std::size_t n) {
    std::scoped_lock lock(ev.alloc_storage_lock_);
    unsigned char* data = nullptr;
    auto out = mint_bytes_block(ev.ffi_runtime_, ev.opaque_heap_, n, data);
    if (data == nullptr)
        return make_void();
    if (n != 0)
        std::memcpy(data, p, n);
    return out;
}
bool RegSplitParts::bytes_copy_out(Evaluator& ev, const EvalValue& v, std::string& out) {
    std::scoped_lock lock(ev.alloc_storage_lock_);
    unsigned char* b = nullptr;
    std::size_t n = 0;
    if (!resolve_bytes(ev.ffi_runtime_, ev.opaque_heap_, v, b, n, nullptr))
        return false;
    out.assign(reinterpret_cast<const char*>(b), n);
    return true;
}
bool RegSplitParts::bytes_store(Evaluator& ev, const EvalValue& v, std::size_t off,
                                const unsigned char* p, std::size_t n) {
    std::scoped_lock lock(ev.alloc_storage_lock_);
    unsigned char* b = nullptr;
    std::size_t len = 0;
    if (!resolve_bytes(ev.ffi_runtime_, ev.opaque_heap_, v, b, len, nullptr) || off > len ||
        n > len - off)
        return false;
    if (n != 0)
        std::memcpy(b + off, p, n);
    return true;
}
int RegSplitParts::bytes_equal(Evaluator& ev, const EvalValue& x, const EvalValue& y) {
    std::scoped_lock lock(ev.alloc_storage_lock_);
    unsigned char *xb = nullptr, *yb = nullptr;
    std::size_t xn = 0, yn = 0;
    if (!resolve_bytes(ev.ffi_runtime_, ev.opaque_heap_, x, xb, xn, nullptr) ||
        !resolve_bytes(ev.ffi_runtime_, ev.opaque_heap_, y, yb, yn, nullptr))
        return -1;
    return (xn == yn && (xn == 0 || std::memcmp(xb, yb, xn) == 0)) ? 1 : 0;
}
void RegSplitParts::register_bytes_primitives(Evaluator& ev) {
    auto err = [&ev](std::string msg) -> EvalValue {
        return make_primitive_error(ev.string_heap_, ev.error_values_, std::move(msg),
                                    ev.primitive_error_counter_ptr());
    };
    auto symbol_name = [&ev](const EvalValue& v, std::string& out) -> bool {
        if (is_symbol(v)) {
            auto name = ev.symbol_name_at(as_symbol_idx(v));
            if (!name)
                return false;
            out = std::move(*name);
            return true;
        }
        if (is_string(v)) {
            out = ev.copy_string_heap_at(static_cast<std::size_t>(as_string_idx(v)));
            return true;
        }
        return false;
    };
    // Caller holds the alloc lock for all three.
    auto resolve = [&ev](const EvalValue& v, unsigned char*& base, std::size_t& len,
                         NativeView* meta = nullptr) -> bool {
        return resolve_bytes(ev.ffi_runtime_, ev.opaque_heap_, v, base, len, meta);
    };
    // Issue #6021: a vector/DB encode loop calls bytes-set! hundreds of
    // times on the same bytes value; taking the global alloc_storage_lock_
    // for every element serialized all workers (profile: futex_wake ~20% CPU).
    // Cache the resolved (base, len) per thread keyed by the opaque word and
    // invalidate on any opaque-slot recycle/free/rewrite epoch bump.
    struct BytesFastResolveEntry {
        std::uint64_t instance = 0;
        std::uint64_t raw = 0;
        std::uint64_t epoch = 0;
        unsigned char* base = nullptr;
        std::size_t len = 0;
    };
    auto resolve_fast = [&ev, resolve](const EvalValue& v, unsigned char*& base,
                                       std::size_t& len) -> bool {
        if (!is_opaque(v))
            return false;
        static thread_local std::array<BytesFastResolveEntry, ::aura::scale::kBits32> fast_cache{};
        const std::uint64_t instance = ev.ffi_runtime_.opaque_instance_id();
        const std::uint64_t raw = static_cast<std::uint64_t>(v.val);
        const std::size_t slot =
            static_cast<std::size_t>((raw ^ (raw >> ::aura::scale::kSeventeen)) & 31u);
        {
            const auto& e = fast_cache[slot];
            const auto epoch = ev.ffi_runtime_.opaque_meta_epoch();
            if (e.instance == instance && e.raw == raw && e.epoch == epoch) {
                base = e.base;
                len = e.len;
                return true;
            }
        }
        std::scoped_lock lock(ev.alloc_storage_lock_);
        if (!resolve(v, base, len))
            return false;
        fast_cache[slot] =
            BytesFastResolveEntry{instance, raw, ev.ffi_runtime_.opaque_meta_epoch(), base, len};
        return true;
    };
    auto mint_view = [&ev](std::size_t owner, std::uint32_t owner_gen, std::size_t off,
                           std::size_t count) -> EvalValue {
        return mint_bytes_view(ev.ffi_runtime_, ev.opaque_heap_, owner, owner_gen, off, count);
    };
    auto mint_bytes = [&ev](std::size_t n, unsigned char*& data_out) -> EvalValue {
        return mint_bytes_block(ev.ffi_runtime_, ev.opaque_heap_, n, data_out);
    };
    auto byte_of = [](const EvalValue& v, unsigned char& out) -> bool {
        if (!is_int(v))
            return false;
        const auto x = as_int(v);
        if (x < 0 || x > ::aura::scale::kMaskFF)
            return false;
        out = static_cast<unsigned char>(x);
        return true;
    };
    // (make-bytes n [fill]) | (make-bytes list-or-vector-of-u8) → bytes
    ev.defer_std_host_prim(
        "make-bytes", [&ev, err, mint_bytes, byte_of](const auto& a) -> EvalValue {
            if (a.empty())
                return err(
                    "make-bytes: expected (make-bytes n [fill]) or (make-bytes list|vector)");
            std::vector<unsigned char> init;
            std::size_t n = 0;
            unsigned char fill = 0;
            if (is_int(a[0])) {
                if (as_int(a[0]) < 0 || as_int(a[0]) > kBytesMax)
                    return err("make-bytes: length must be in [0, 2^40]");
                n = static_cast<std::size_t>(as_int(a[0]));
                if (a.size() >= 2 && !byte_of(a[1], fill))
                    return err("make-bytes: fill must be an integer in [0, 255]");
            } else if (is_vector(a[0]) || is_pair(a[0]) || types::is_void(a[0])) {
                auto take = [&](const EvalValue& e) -> bool {
                    unsigned char b = 0;
                    if (!byte_of(e, b))
                        return false;
                    init.push_back(b);
                    return true;
                };
                if (is_vector(a[0])) {
                    const auto vid = as_vector_idx(a[0]);
                    const auto vh = ev.vector_heap();
                    if (vid >= vh.size())
                        return err("make-bytes: invalid vector");
                    for (const auto& e : vh[vid])
                        if (!take(e))
                            return err("make-bytes: every element must be an integer in [0, 255]");
                } else {
                    EvalValue cur = a[0];
                    while (is_pair(cur)) {
                        const auto pid = static_cast<std::size_t>(as_pair_idx(cur));
                        if (pid >= ev.pairs_.size())
                            return err("make-bytes: invalid list");
                        const auto car = ev.pairs_.load_car(PairSlotId::from_size(pid));
                        const auto cdr = ev.pairs_.load_cdr(PairSlotId::from_size(pid));
                        if (!take(car))
                            return err("make-bytes: every element must be an integer in [0, 255]");
                        cur = cdr;
                    }
                }
                n = init.size();
            } else {
                return err("make-bytes: expected a length, a list or a vector");
            }
            std::scoped_lock lock(ev.alloc_storage_lock_);
            unsigned char* data = nullptr;
            auto out = mint_bytes(n, data);
            if (data == nullptr)
                return err("make-bytes: out of memory");
            if (!init.empty())
                std::memcpy(data, init.data(), n);
            else if (fill != 0)
                std::memset(data, fill, n);
            return out;
        });
    ev.defer_std_host_prim("bytes?", [resolve_fast](const auto& a) -> EvalValue {
        if (a.empty())
            return make_bool(false);
        unsigned char* b = nullptr;
        std::size_t n = 0;
        return make_bool(resolve_fast(a[0], b, n));
    });
    ev.defer_std_host_prim("bytes-length", [err, resolve_fast](const auto& a) -> EvalValue {
        unsigned char* b = nullptr;
        std::size_t n = 0;
        if (a.empty() || !resolve_fast(a[0], b, n))
            return err("bytes-length: expected bytes");
        return make_int(static_cast<std::int64_t>(n));
    });
    struct KindCacheEntry {
        std::uint64_t instance = 0;
        std::int64_t raw = 0;
        Kind kind{};
    };
    auto resolve_kind_fast = [&ev, symbol_name](const EvalValue& v, Kind& out) -> bool {
        if (is_symbol(v)) {
            static thread_local std::array<KindCacheEntry, 16> kcache{};
            const auto inst = ev.instance_id();
            auto& slot = kcache[static_cast<std::size_t>(v.val ^ (v.val >> 7)) & 15u];
            if (slot.instance == inst && slot.raw == v.val) {
                out = slot.kind;
                return true;
            }
            std::string kname;
            if (!symbol_name(v, kname) || !parse_kind(kname, out))
                return false;
            slot = KindCacheEntry{inst, v.val, out};
            return true;
        }
        std::string kname;
        return symbol_name(v, kname) && parse_kind(kname, out);
    };
    // (bytes-ref b offset [kind]) → int | float. kind defaults to u8.
    ev.defer_std_host_prim(
        "bytes-ref", [err, resolve_fast, resolve_kind_fast](const auto& a) -> EvalValue {
            Kind k;
            if (a.size() >= 3 && !resolve_kind_fast(a[2], k))
                return err("bytes-ref: kind must be u8 i8 u16le u16be i16le i16be u32le u32be "
                           "i32le i32be u64le u64be i64le i64be f32le f32be f64le f64be");
            if (a.size() < 2 || !is_int(a[1]))
                return err("bytes-ref: expected (bytes-ref bytes offset [kind])");
            unsigned char* b = nullptr;
            std::size_t n = 0;
            if (!resolve_fast(a[0], b, n))
                return err("bytes-ref: expected bytes");
            const auto off = as_int(a[1]);
            const auto w = scalar_width(k.s);
            if (off < 0 || static_cast<std::uint64_t>(off) + w > n)
                return err(std::format(
                    "bytes-ref: {} bytes at offset {} out of range for length {}", w, off, n));
            std::array<unsigned char, 8> buf{};
            std::memcpy(buf.data(), b + off, w);
            order(buf.data(), w, k.big);
            switch (k.s) {
                case Scalar::U8:
                    return make_int(buf[0]);
                case Scalar::I8:
                    return make_int(static_cast<std::int8_t>(buf[0]));
                case Scalar::U16: {
                    std::uint16_t x = 0;
                    std::memcpy(&x, buf.data(), 2);
                    return make_int(x);
                }
                case Scalar::I16: {
                    std::int16_t x = 0;
                    std::memcpy(&x, buf.data(), 2);
                    return make_int(x);
                }
                case Scalar::U32: {
                    std::uint32_t x = 0;
                    std::memcpy(&x, buf.data(), 4);
                    return make_int(x);
                }
                case Scalar::I32: {
                    std::int32_t x = 0;
                    std::memcpy(&x, buf.data(), 4);
                    return make_int(x);
                }
                case Scalar::U64: {
                    std::uint64_t x = 0;
                    std::memcpy(&x, buf.data(), 8);
                    if (x > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) ||
                        !types::fits_fixnum(static_cast<std::int64_t>(x)))
                        return err("bytes-ref: u64 value does not fit a fixnum");
                    return make_int(static_cast<std::int64_t>(x));
                }
                case Scalar::I64: {
                    std::int64_t x = 0;
                    std::memcpy(&x, buf.data(), 8);
                    if (!types::fits_fixnum(x))
                        return err("bytes-ref: i64 value does not fit a fixnum");
                    return make_int(x);
                }
                case Scalar::F32: {
                    float x = 0;
                    std::memcpy(&x, buf.data(), 4);
                    return make_float(static_cast<double>(x));
                }
                case Scalar::F64: {
                    double x = 0;
                    std::memcpy(&x, buf.data(), 8);
                    return make_float(x);
                }
            }
            return make_void();
        });
    // (bytes-set! b offset value [kind]) → void.
    ev.defer_std_host_prim(
        "bytes-set!",
        [err, resolve_fast, symbol_name, resolve_kind_fast](const auto& a) -> EvalValue {
            Kind k;
            if (a.size() >= 4 && !resolve_kind_fast(a[3], k))
                return err("bytes-set!: kind must be u8 i8 u16le u16be i16le i16be u32le u32be "
                           "i32le i32be u64le u64be i64le i64be f32le f32be f64le f64be");
            if (a.size() < 3 || !is_int(a[1]) || !(is_int(a[2]) || is_float(a[2])))
                return err("bytes-set!: expected (bytes-set! bytes offset value [kind])");
            const bool fl = k.s == Scalar::F32 || k.s == Scalar::F64;
            if (!fl && !is_int(a[2])) {
                std::string kname = "u8";
                if (a.size() >= 4)
                    (void)symbol_name(a[3], kname);
                return err(std::format("bytes-set!: {} needs an integer", kname));
            }
            std::array<unsigned char, 8> buf{};
            const auto w = scalar_width(k.s);
            if (fl) {
                const double d =
                    is_float(a[2]) ? as_float(a[2]) : static_cast<double>(as_int(a[2]));
                if (k.s == Scalar::F32) {
                    const auto f = static_cast<float>(d);
                    std::memcpy(buf.data(), &f, 4);
                } else {
                    std::memcpy(buf.data(), &d, 8);
                }
            } else {
                const auto x = as_int(a[2]);
                const bool sgn = k.s == Scalar::I8 || k.s == Scalar::I16 || k.s == Scalar::I32 ||
                                 k.s == Scalar::I64;
                const auto bits = static_cast<int>(w * 8);
                bool ok = true;
                if (bits < ::aura::scale::kBits64) {
                    const std::int64_t lo = sgn ? -(std::int64_t{1} << (bits - 1)) : 0;
                    const std::int64_t hi =
                        sgn ? (std::int64_t{1} << (bits - 1)) - 1 : (std::int64_t{1} << bits) - 1;
                    ok = x >= lo && x <= hi;
                } else if (!sgn) {
                    ok = x >= 0;
                }
                if (!ok) {
                    std::string kname = "u8";
                    if (a.size() >= 4)
                        (void)symbol_name(a[3], kname);
                    return err(std::format("bytes-set!: {} out of range for {}", x, kname));
                }
                const auto u = static_cast<std::uint64_t>(x);
                std::memcpy(buf.data(), &u, 8); // low w bytes in native order (little or big)
                if constexpr (std::endian::native == std::endian::big)
                    std::memmove(buf.data(), buf.data() + (8 - w), w);
            }
            order(buf.data(), w, k.big);
            unsigned char* b = nullptr;
            std::size_t n = 0;
            if (!resolve_fast(a[0], b, n))
                return err("bytes-set!: expected bytes");
            const auto off = as_int(a[1]);
            if (off < 0 || static_cast<std::uint64_t>(off) + w > n)
                return err(std::format(
                    "bytes-set!: {} bytes at offset {} out of range for length {}", w, off, n));
            std::memcpy(b + off, buf.data(), w);
            return make_void();
        });
    auto numeric_elements = [&ev, err](const EvalValue& v, const char* prim,
                                       std::vector<EvalValue>& out) -> bool {
        if (is_vector(v)) {
            const auto vid = as_vector_idx(v);
            const auto vh = ev.vector_heap();
            if (vid >= vh.size()) {
                err(std::format("{}: invalid vector", prim));
                return false;
            }
            out.reserve(vh[vid].size());
            for (const auto& e : vh[vid])
                out.push_back(e);
            return true;
        }
        if (is_pair(v) || types::is_void(v)) {
            EvalValue cur = v;
            while (is_pair(cur)) {
                const auto pid = static_cast<std::size_t>(as_pair_idx(cur));
                if (pid >= ev.pairs_.size()) {
                    err(std::format("{}: invalid list", prim));
                    return false;
                }
                out.push_back(ev.pairs_.load_car(PairSlotId::from_size(pid)));
                cur = ev.pairs_.load_cdr(PairSlotId::from_size(pid));
            }
            if (!types::is_void(cur)) {
                err(std::format("{}: expected a proper list or vector", prim));
                return false;
            }
            return true;
        }
        err(std::format("{}: expected a numeric vector or list", prim));
        return false;
    };
    // Issue #6055: bulk vector/list → typed bytes write. This is the native
    // equivalent of the per-element bytes-set! loop used by wire encoders
    // (512-d pgvector f32be). Returns the number of bytes written.
    ev.defer_std_host_prim(
        "bytes-write-vector!",
        [&ev, err, resolve_fast, symbol_name, numeric_elements](const auto& a) -> EvalValue {
            Kind k;
            std::string kname = "u8";
            if (a.size() >= 4 && (!symbol_name(a[3], kname) || !parse_kind(kname, k)))
                return err("bytes-write-vector!: kind must be u8 i8 u16le u16be i16le i16be "
                           "u32le u32be i32le i32be u64le u64be i64le i64be f32le f32be "
                           "f64le f64be");
            if (a.size() < 3 || !is_int(a[1]))
                return err("bytes-write-vector!: expected (bytes-write-vector! bytes offset "
                           "vector [kind])");
            std::vector<EvalValue> elems;
            if (!numeric_elements(a[2], "bytes-write-vector!", elems))
                return err("bytes-write-vector!: every element must be numeric");
            const auto w = scalar_width(k.s);
            const auto count = elems.size();
            if (count > static_cast<std::size_t>(kBytesMax) / w)
                return err("bytes-write-vector!: result longer than 2^40 bytes");
            const auto total = count * w;
            const auto off = as_int(a[1]);
            if (off < 0 ||
                static_cast<std::uint64_t>(off) + total > static_cast<std::uint64_t>(kBytesMax))
                return err("bytes-write-vector!: offset out of range");
            unsigned char* b = nullptr;
            std::size_t n = 0;
            if (!resolve_fast(a[0], b, n))
                return err("bytes-write-vector!: expected bytes");
            if (static_cast<std::uint64_t>(off) + total > n)
                return err(std::format(
                    "bytes-write-vector!: {} bytes at offset {} out of range for length {}", total,
                    off, n));
            const bool fl = k.s == Scalar::F32 || k.s == Scalar::F64;
            unsigned char* dst = b + off;
            for (const auto& e : elems) {
                std::array<unsigned char, 8> buf{};
                if (fl) {
                    if (!is_int(e) && !is_float(e))
                        return err(std::format("bytes-write-vector!: {} needs a number", kname));
                    const double d = is_float(e) ? as_float(e) : static_cast<double>(as_int(e));
                    if (k.s == Scalar::F32) {
                        const auto f = static_cast<float>(d);
                        std::memcpy(buf.data(), &f, 4);
                    } else {
                        std::memcpy(buf.data(), &d, 8);
                    }
                } else {
                    if (!is_int(e))
                        return err(std::format("bytes-write-vector!: {} needs an integer", kname));
                    const auto x = as_int(e);
                    const bool sgn = k.s == Scalar::I8 || k.s == Scalar::I16 ||
                                     k.s == Scalar::I32 || k.s == Scalar::I64;
                    const auto bits = static_cast<int>(w * 8);
                    bool ok = true;
                    if (bits < ::aura::scale::kBits64) {
                        const std::int64_t lo = sgn ? -(std::int64_t{1} << (bits - 1)) : 0;
                        const std::int64_t hi = sgn ? (std::int64_t{1} << (bits - 1)) - 1
                                                    : (std::int64_t{1} << bits) - 1;
                        ok = x >= lo && x <= hi;
                    } else if (!sgn) {
                        ok = x >= 0;
                    }
                    if (!ok)
                        return err(
                            std::format("bytes-write-vector!: {} out of range for {}", x, kname));
                    const auto u = static_cast<std::uint64_t>(x);
                    std::memcpy(buf.data(), &u, 8);
                    if constexpr (std::endian::native == std::endian::big)
                        std::memmove(buf.data(), buf.data() + (8 - w), w);
                }
                order(buf.data(), w, k.big);
                std::memcpy(dst, buf.data(), w);
                dst += w;
            }
            return make_int(static_cast<std::int64_t>(total));
        });
    auto read_vector_impl = [&ev, err, resolve_fast, symbol_name](const auto& a,
                                                                  const char* prim) -> EvalValue {
        Kind k;
        std::string kname = std::string(prim) == "bytes->f64vector" ? "f64le" : "u8";
        if (a.size() >= 4) {
            if (!symbol_name(a[3], kname) || !parse_kind(kname, k))
                return err(std::format(
                    "{}: kind must be u8 i8 u16le u16be i16le i16be u32le u32be i32le i32be "
                    "u64le u64be i64le i64be f32le f32be f64le f64be",
                    prim));
        } else if (!parse_kind(kname, k)) {
            return err(std::format("{}: invalid kind", prim));
        }
        if (a.size() < 3 || !is_int(a[1]) || !is_int(a[2]))
            return err(std::format("{}: expected ({} bytes offset count [kind])", prim, prim));
        const auto off = as_int(a[1]);
        const auto count = as_int(a[2]);
        const auto w = scalar_width(k.s);
        if (off < 0 || count < 0)
            return err(std::format("{}: offset and count must be non-negative", prim));
        if (static_cast<std::uint64_t>(count) > static_cast<std::uint64_t>(kBytesMax) / w)
            return err(std::format("{}: count too large", prim));
        const auto total = static_cast<std::size_t>(count) * w;
        if (static_cast<std::uint64_t>(off) + total > static_cast<std::uint64_t>(kBytesMax))
            return err(std::format("{}: range out of bounds", prim));
        unsigned char* b = nullptr;
        std::size_t n = 0;
        if (!resolve_fast(a[0], b, n))
            return err(std::format("{}: expected bytes", prim));
        if (static_cast<std::uint64_t>(off) + total > n)
            return err(std::format("{}: {} bytes at offset {} out of range for length {}", prim,
                                   total, off, n));
        std::vector<EvalValue> items;
        items.reserve(static_cast<std::size_t>(count));
        const unsigned char* src = b + off;
        for (std::int64_t i = 0; i < count; ++i) {
            std::array<unsigned char, 8> buf{};
            std::memcpy(buf.data(), src, w);
            src += w;
            order(buf.data(), w, k.big);
            switch (k.s) {
                case Scalar::U8:
                    items.push_back(make_int(buf[0]));
                    break;
                case Scalar::I8:
                    items.push_back(make_int(static_cast<std::int8_t>(buf[0])));
                    break;
                case Scalar::U16: {
                    std::uint16_t x = 0;
                    std::memcpy(&x, buf.data(), 2);
                    items.push_back(make_int(x));
                    break;
                }
                case Scalar::I16: {
                    std::int16_t x = 0;
                    std::memcpy(&x, buf.data(), 2);
                    items.push_back(make_int(x));
                    break;
                }
                case Scalar::U32: {
                    std::uint32_t x = 0;
                    std::memcpy(&x, buf.data(), 4);
                    items.push_back(make_int(x));
                    break;
                }
                case Scalar::I32: {
                    std::int32_t x = 0;
                    std::memcpy(&x, buf.data(), 4);
                    items.push_back(make_int(x));
                    break;
                }
                case Scalar::U64: {
                    std::uint64_t x = 0;
                    std::memcpy(&x, buf.data(), 8);
                    if (x > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) ||
                        !types::fits_fixnum(static_cast<std::int64_t>(x)))
                        return err(std::format("{}: u64 value does not fit a fixnum", prim));
                    items.push_back(make_int(static_cast<std::int64_t>(x)));
                    break;
                }
                case Scalar::I64: {
                    std::int64_t x = 0;
                    std::memcpy(&x, buf.data(), 8);
                    if (!types::fits_fixnum(x))
                        return err(std::format("{}: i64 value does not fit a fixnum", prim));
                    items.push_back(make_int(x));
                    break;
                }
                case Scalar::F32: {
                    float x = 0;
                    std::memcpy(&x, buf.data(), 4);
                    items.push_back(make_float(static_cast<double>(x)));
                    break;
                }
                case Scalar::F64: {
                    double x = 0;
                    std::memcpy(&x, buf.data(), 8);
                    items.push_back(make_float(x));
                    break;
                }
            }
        }
        const auto vid = ev.mint_vector(std::move(items), /*check_quota=*/true);
        return make_vector(vid);
    };
    ev.defer_std_host_prim("bytes-read-vector", [read_vector_impl](const auto& a) -> EvalValue {
        return read_vector_impl(a, "bytes-read-vector");
    });
    ev.defer_std_host_prim("bytes->f64vector", [read_vector_impl](const auto& a) -> EvalValue {
        return read_vector_impl(a, "bytes->f64vector");
    });
    // Issue #6054: native mutable string builder. The builder is an opaque
    // native handle (owner block + finalizer), so writes append to one
    // contiguous std::string instead of consing a pair per segment.
    auto mint_builder = [&ev, err]() -> EvalValue {
        auto* builder = new StringBuilderState();
        std::scoped_lock lock(ev.alloc_storage_lock_);
        auto& oh = ev.opaque_heap_;
        auto hpacked = ev.ffi_runtime_.mint_opaque_slot(oh, builder);
        if (hpacked == ~std::uint64_t{0}) {
            const auto slot = static_cast<std::uint32_t>(oh.size());
            oh.push_back(builder);
            ev.ffi_runtime_.note_appended_opaque(oh);
            hpacked = types::pack_opaque_index(slot, 0);
        }
        aura::core::lifetime::note_ffi_opaque_create_exempt("external-native-addr");
        ev.ffi_runtime_.add_native_handle(types::opaque_slot_index(hpacked),
                                          aura::compiler::void_from_fn(&aura_string_builder_free),
                                          std::string(kBuilderTag));
        return types::make_opaque(hpacked);
    };
    auto builder_of = [&ev](const EvalValue& v) -> StringBuilderState* {
        if (!is_opaque(v))
            return nullptr;
        void* ptr = nullptr;
        if (!ev.ffi_runtime_.live_tagged_handle(ev.opaque_heap_, types::as_opaque_idx(v),
                                                kBuilderTag, ptr))
            return nullptr;
        return static_cast<StringBuilderState*>(ptr);
    };
    ev.defer_std_host_prim("string-builder:make",
                           [mint_builder](const auto&) -> EvalValue { return mint_builder(); });
    ev.defer_std_host_prim(
        "string-builder:append!", [&ev, err, builder_of](const auto& a) -> EvalValue {
            if (a.size() < 2)
                return err(
                    "string-builder:append!: expected (string-builder:append! builder text ...)");
            std::vector<std::string> parts;
            parts.reserve(a.size() - 1);
            for (std::size_t i = 1; i < a.size(); ++i) {
                if (!is_string(a[i]))
                    return err("string-builder:append!: expected string arguments");
                parts.push_back(
                    ev.copy_string_heap_at(static_cast<std::size_t>(as_string_idx(a[i]))));
            }
            std::scoped_lock lock(ev.alloc_storage_lock_);
            auto* builder = builder_of(a[0]);
            if (builder == nullptr)
                return err("string-builder:append!: expected a string builder");
            std::size_t extra = 0;
            for (const auto& part : parts)
                extra += part.size();
            builder->data.reserve(builder->data.size() + extra);
            for (const auto& part : parts)
                builder->data.append(part);
            return make_void();
        });
    ev.defer_std_host_prim(
        "string-builder:append-char!", [&ev, err, builder_of](const auto& a) -> EvalValue {
            if (a.size() < 2 || !is_int(a[1]) || !aura::compiler::unicode_scalar(as_int(a[1])))
                return err("string-builder:append-char!: expected a character");
            const auto cp = as_int(a[1]);
            std::scoped_lock lock(ev.alloc_storage_lock_);
            auto* builder = builder_of(a[0]);
            if (builder == nullptr)
                return err("string-builder:append-char!: expected a string builder");
            aura::compiler::utf8_append(builder->data, cp);
            return make_void();
        });
    ev.defer_std_host_prim(
        "string-builder:to-string", [&ev, err, builder_of](const auto& a) -> EvalValue {
            if (a.empty())
                return err("string-builder:to-string: expected a string builder");
            std::string text;
            {
                std::scoped_lock lock(ev.alloc_storage_lock_);
                auto* builder = builder_of(a[0]);
                if (builder == nullptr)
                    return err("string-builder:to-string: expected a string builder");
                text = builder->data;
            }
            return make_string(ev.string_heap_mut().mint(std::move(text)));
        });
    // (bytes-slice b start [end]) → bytes sharing b's memory (no copy).
    ev.defer_std_host_prim(
        "bytes-slice", [&ev, err, resolve, mint_view](const auto& a) -> EvalValue {
            if (a.size() < 2 || !is_int(a[1]) || (a.size() >= 3 && !is_int(a[2])))
                return err("bytes-slice: expected (bytes-slice bytes start [end])");
            std::scoped_lock lock(ev.alloc_storage_lock_);
            unsigned char* b = nullptr;
            std::size_t n = 0;
            NativeView m;
            if (!resolve(a[0], b, n, &m))
                return err("bytes-slice: expected bytes");
            const auto s = as_int(a[1]);
            const auto e = a.size() >= 3 ? as_int(a[2]) : static_cast<std::int64_t>(n);
            if (s < 0 || e < s || static_cast<std::uint64_t>(e) > n)
                return err(
                    std::format("bytes-slice: [{}, {}) out of range for length {}", s, e, n));
            return mint_view(m.owner, m.owner_gen, m.offset + static_cast<std::size_t>(s),
                             static_cast<std::size_t>(e - s));
        });
    // (bytes-append b ...) → new bytes (a copy, also of a single argument).
    ev.defer_std_host_prim("bytes-append",
                           [&ev, err, resolve, mint_bytes](const auto& a) -> EvalValue {
                               std::scoped_lock lock(ev.alloc_storage_lock_);
                               std::size_t total = 0;
                               std::vector<std::pair<unsigned char*, std::size_t>> parts;
                               parts.reserve(a.size());
                               for (const auto& v : a) {
                                   unsigned char* b = nullptr;
                                   std::size_t n = 0;
                                   if (!resolve(v, b, n))
                                       return err("bytes-append: every argument must be bytes");
                                   total += n;
                                   if (total > static_cast<std::size_t>(kBytesMax))
                                       return err("bytes-append: result longer than 2^40");
                                   parts.emplace_back(b, n);
                               }
                               // Copy the parts first: minting may grow opaque_heap_, but the
                               // blocks themselves never move, so the pointers stay valid.
                               unsigned char* data = nullptr;
                               auto out = mint_bytes(total, data);
                               if (data == nullptr)
                                   return err("bytes-append: out of memory");
                               for (const auto& [p, n] : parts) {
                                   if (n != 0)
                                       std::memcpy(data, p, n);
                                   data += n;
                               }
                               return out;
                           });
    // (bytes-copy! dst at src) → void; overlapping ranges are fine.
    ev.defer_std_host_prim("bytes-copy!", [err, resolve_fast](const auto& a) -> EvalValue {
        if (a.size() < 3 || !is_int(a[1]))
            return err("bytes-copy!: expected (bytes-copy! dst at src)");
        unsigned char *d = nullptr, *s = nullptr;
        std::size_t dn = 0, sn = 0;
        if (!resolve_fast(a[0], d, dn) || !resolve_fast(a[2], s, sn))
            return err("bytes-copy!: dst and src must be bytes");
        const auto at = as_int(a[1]);
        if (at < 0 || static_cast<std::uint64_t>(at) + sn > dn)
            return err(std::format("bytes-copy!: {} bytes at {} do not fit length {}", sn, at, dn));
        if (sn != 0)
            std::memmove(d + at, s, sn);
        return make_void();
    });
    // (bytes-compare a b) → -1 | 0 | 1, unsigned lexicographic.
    ev.defer_std_host_prim("bytes-compare", [err, resolve_fast](const auto& a) -> EvalValue {
        unsigned char *x = nullptr, *y = nullptr;
        std::size_t xn = 0, yn = 0;
        if (a.size() < 2 || !resolve_fast(a[0], x, xn) || !resolve_fast(a[1], y, yn))
            return err("bytes-compare: expected two bytes");
        const auto m = std::min(xn, yn);
        const int c = m == 0 ? 0 : std::memcmp(x, y, m);
        if (c != 0)
            return make_int(c < 0 ? -1 : 1);
        return make_int(xn == yn ? 0 : (xn < yn ? -1 : 1));
    });
    ev.defer_std_host_prim("bytes=?", [err, resolve_fast](const auto& a) -> EvalValue {
        unsigned char *x = nullptr, *y = nullptr;
        std::size_t xn = 0, yn = 0;
        if (a.size() < 2 || !resolve_fast(a[0], x, xn) || !resolve_fast(a[1], y, yn))
            return err("bytes=?: expected two bytes");
        return make_bool(xn == yn && (xn == 0 || std::memcmp(x, y, xn) == 0));
    });
    // (bytes->list b) → list of u8.
    ev.defer_std_host_prim("bytes->list", [&ev, err, resolve](const auto& a) -> EvalValue {
        std::vector<unsigned char> copy;
        {
            std::scoped_lock lock(ev.alloc_storage_lock_);
            unsigned char* b = nullptr;
            std::size_t n = 0;
            if (a.empty() || !resolve(a[0], b, n))
                return err("bytes->list: expected bytes");
            copy.assign(b, b + n);
        }
        EvalValue out = make_void();
        for (auto it = copy.rbegin(); it != copy.rend(); ++it)
            out = make_pair(ev.mint_pair(make_int(*it), out, false));
        return out;
    });
    // (string->bytes s) → UTF-8 bytes of s.
    ev.defer_std_host_prim("string->bytes", [&ev, err, mint_bytes](const auto& a) -> EvalValue {
        if (a.empty() || !is_string(a[0]))
            return err("string->bytes: expected a string");
        const auto text = ev.copy_string_heap_at(static_cast<std::size_t>(as_string_idx(a[0])));
        if (text.size() > static_cast<std::size_t>(kBytesMax))
            return err("string->bytes: string longer than 2^40 bytes");
        std::scoped_lock lock(ev.alloc_storage_lock_);
        unsigned char* data = nullptr;
        auto out = mint_bytes(text.size(), data);
        if (data == nullptr)
            return err("string->bytes: out of memory");
        if (!text.empty())
            std::memcpy(data, text.data(), text.size());
        return out;
    });
    // (bytes->string b) → string; ill-formed UTF-8 is an error that names
    // the first bad offset.
    ev.defer_std_host_prim("bytes->string", [&ev, err, resolve](const auto& a) -> EvalValue {
        std::string text;
        {
            std::scoped_lock lock(ev.alloc_storage_lock_);
            unsigned char* b = nullptr;
            std::size_t n = 0;
            if (a.empty() || !resolve(a[0], b, n))
                return err("bytes->string: expected bytes");
            text.assign(reinterpret_cast<const char*>(b), n);
        }
        // RFC 3629 well-formedness: no overlongs, no surrogates, <= U+10FFFF.
        const auto* p = reinterpret_cast<const unsigned char*>(text.data());
        const std::size_t n = text.size();
        std::size_t i = 0;
        while (i < n) {
            const unsigned c = p[i];
            std::size_t len = 0;
            unsigned lo = ::aura::scale::kHighBit80, hi = 0xBF;
            if (c < ::aura::scale::kHighBit80) {
                ++i;
                continue;
            } else if (c >= 0xC2 && c <= 0xDF) {
                len = 2;
            } else if (c >= 0xE0 && c <= 0xEF) {
                len = 3;
                if (c == 0xE0)
                    lo = 0xA0;
                else if (c == 0xED)
                    hi = 0x9F;
            } else if (c >= 0xF0 && c <= 0xF4) {
                len = 4;
                if (c == 0xF0)
                    lo = 0x90;
                else if (c == 0xF4)
                    hi = 0x8F;
            } else {
                return err(std::format("bytes->string: invalid UTF-8 at offset {}", i));
            }
            if (i + len > n)
                return err(std::format("bytes->string: truncated UTF-8 at offset {}", i));
            for (std::size_t j = 1; j < len; ++j) {
                const unsigned cc = p[i + j];
                const unsigned l = j == 1 ? lo : 0x80u;
                const unsigned h = j == 1 ? hi : 0xBFu;
                if (cc < l || cc > h)
                    return err(std::format("bytes->string: invalid UTF-8 at offset {}", i));
            }
            i += len;
        }
        return make_string(ev.string_heap_mut().mint(std::move(text)));
    });
}
} // namespace aura::compiler::primitives_detail
