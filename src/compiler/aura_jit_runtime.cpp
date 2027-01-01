#include "core/scale_constants.hh"
// aura_jit_runtime.cpp — JIT runtime functions for closure/cell/pair/prim ops
// These are compiled as regular C++ and registered in the ORC JIT as symbols.
#include "core/runtime_config.hh"
#include "compiler/ffi_addr.hh" // #4936 named JIT/FFI addresses
#include <atomic>
#include <charconv> // Issue #5933: full numeric string parse
#include <cmath>
#include <optional>     // Issue #5994: per-call String argument storage
#include <system_error> // Issue #5933: std::errc // std::memory_order_relaxed — lifetime_pin.hh uses std::atomic but doesn't include <atomic> itself (relies on transitive include from consumer TUs like render_primitives.cpp; we explicitly include it here since aura_jit_runtime.cpp doesn't pull it transitively).
#include "core/atomic_fence_port.h"
#include "../../lib/aura_value_abi.h"  // Issue #6049: inline float codec macros
#include "compiler/value_tags.h"       // Issue #5640: OSR cell/closure bridge tags
#include "compiler/float_repr.hh"      // Issue #4468: display/write float spelling
#include "compiler/lock_order_audit.h" // #4083: skip workspace re-lock under the guard
#include "compiler/typed_mutation_audit.h" // #2666 production_defaults_active for residual remount default
#include "compiler/security_capabilities.h" // #3720/#4018 kEffectMutate for JIT hash/cell writes
#include "core/lifetime_pin.hh" // Issue #2293: aura::core::lifetime::pin_linear_root / unpin_linear_root
#include "core/provenance_tracker.hh" // Issue #4036: multi_tenant_env_active for closure free arm
#include "core/sandbox.hh"            // Issue #4036: is_strict for closure free arm
#include "core/workspace_epoch.hh"    // Issue #4388: cache-hit republish re-samples mutation epoch
#include "observability_metrics.h"    // CompilerMetrics full def (aura_get_aot_metrics returns it)
#include "jit_assumptions.hh"         // Issue #4600: DeoptStorms + stats for guard-deopt notes
// Issue #5640: IR-interpreter bridge. An OSR handoff from an interpreted
// tail chain carries the interpreter's per-instance cell refs (re-based
// into kClosureIdHighBit by service_exec_jit) and IR closure ids (already
// in that namespace). The native cell get/set and closure dispatch route
// those values to the active interpreter instead of the runtime heaps.
// Weak: test/tool links without the IR executor keep the old behaviour.
extern "C" int aura_ir_bridge_cell_get(std::uint64_t idx, std::int64_t* out) noexcept
    __attribute__((weak));
extern "C" int aura_ir_bridge_cell_set(std::uint64_t idx, std::int64_t val) noexcept
    __attribute__((weak));
extern "C" int aura_ir_bridge_call_closure(std::uint64_t closure_id, const std::int64_t* args,
                                           std::uint32_t argc, std::int64_t* out) noexcept
    __attribute__((weak));
// Issue #5640: primitives loaded from a define/let cell are ordinary values
// in the OpCall callee slot; the native dispatch refuses them and used to
// unwind the whole frame, replaying side effects on the interpreter retry.
// This helper (service.ixx) runs the primitive through the same
// invoke_prim_with_telemetry choke the interpreter uses.
extern "C" int aura_jit_call_primitive_slot(std::int64_t slot, std::int64_t* args,
                                            std::int32_t argc, std::int64_t* out)
    __attribute__((weak));
// Issue #6181: call a tree-walker evaluator closure from native code (generic
// OpCall/OpApply target) through the service's evaluator bridge.
extern "C" int aura_jit_call_tw_closure(std::int64_t closure_val, const std::int64_t* args,
                                        std::int32_t argc, std::int64_t* out) __attribute__((weak));
// Issue #5717: fallback FFI closure dispatch (service.ixx) for Opaque/Handle
// arguments, Opaque return, or interpreter-exact type error diagnostics.
extern "C" int aura_jit_call_ffi_closure(std::uint64_t fidx, std::int64_t* args, std::int32_t argc,
                                         std::int64_t* out) __attribute__((weak));
extern "C" double aura_float_ref(std::int64_t val);
extern "C" std::int64_t aura_alloc_float(double value);
extern "C" const char* aura_jit_pool_string(std::size_t idx);
extern "C" std::int64_t aura_alloc_string(const char* text);
// Issue #5699: tagged aura_ext call. Strong definition lives with the FFI
// host. A binary that does not link it leaves the symbol null and falls
// through to aura_jit_call_ffi_closure, which stays native.
extern "C" int aura_ext_invoke(void* fn, const std::int64_t* args, std::size_t nargs, int mode,
                               std::int64_t* out, char* err, std::size_t err_cap)
    __attribute__((weak));
namespace {
constexpr std::size_t kJitFfiFastCap = 256;
constexpr int kJitFfiMaxInt = 16;
constexpr int kJitFfiMaxSse = 8;
constexpr int kJitFfiMaxArgs = kJitFfiMaxInt + kJitFfiMaxSse;
struct JitFfiFastDesc {
    std::atomic<std::uint32_t> seq{0}; // even = stable, odd = writer active
    // Issue #6347: payload fields are relaxed atomics so the lock-free reader
    // and the registering thread never form a C++ data race; the seqlock
    // fences provide the generation snapshot. Aligned scalars are zero-cost
    // on arm64/x86-64.
    std::atomic<const void*> owner_sh{nullptr};
    std::atomic<void*> fn_ptr{nullptr};
    std::atomic<int> ret_type{0};
    std::atomic<int> nargs{0};
    std::array<std::atomic<int>, kJitFfiMaxArgs> arg_types{};
    std::atomic<bool> fast_ok{false};
};
std::atomic<const void*> g_jit_ffi_fast_owner{nullptr};
std::array<JitFfiFastDesc, kJitFfiFastCap> g_jit_ffi_fast_slots{};
std::mutex g_jit_ffi_fast_write_mu;
// This trampoline indexes the caller's flat int/double argv arrays by design;
// bounds are checked by the caller's argc switch before it is called.
// NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic)
inline std::int64_t jit_ffi_call_i64(void* fn_ptr, const std::int64_t* ic, int ni, const double* dc,
                                     int nd) {
    if (nd == 0) {
        switch (ni) {
            case 0:
                return reinterpret_cast<std::int64_t (*)()>(fn_ptr)();
            case 1:
                return reinterpret_cast<std::int64_t (*)(std::int64_t)>(fn_ptr)(ic[0]);
            case 2:
                return reinterpret_cast<std::int64_t (*)(std::int64_t, std::int64_t)>(fn_ptr)(
                    ic[0], ic[1]);
            case 3:
                return reinterpret_cast<std::int64_t (*)(std::int64_t, std::int64_t, std::int64_t)>(
                    fn_ptr)(ic[0], ic[1], ic[2]);
            case 4:
                return reinterpret_cast<std::int64_t (*)(std::int64_t, std::int64_t, std::int64_t,
                                                         std::int64_t)>(fn_ptr)(ic[0], ic[1], ic[2],
                                                                                ic[3]);
            case 5:
                return reinterpret_cast<std::int64_t (*)(std::int64_t, std::int64_t, std::int64_t,
                                                         std::int64_t, std::int64_t)>(fn_ptr)(
                    ic[0], ic[1], ic[2], ic[3], ic[4]);
            case 6:
                return reinterpret_cast<std::int64_t (*)(std::int64_t, std::int64_t, std::int64_t,
                                                         std::int64_t, std::int64_t, std::int64_t)>(
                    fn_ptr)(ic[0], ic[1], ic[2], ic[3], ic[4], ic[5]);
            default:
                return reinterpret_cast<std::int64_t (*)(
                    std::int64_t, std::int64_t, std::int64_t, std::int64_t, std::int64_t,
                    std::int64_t, std::int64_t, std::int64_t, std::int64_t, std::int64_t,
                    std::int64_t, std::int64_t, std::int64_t, std::int64_t, std::int64_t,
                    std::int64_t)>(fn_ptr)(ic[0], ic[1], ic[2], ic[3], ic[4], ic[5], ic[6], ic[7],
                                           ic[8], ic[9], ic[10], ic[11], ic[12], ic[13], ic[14],
                                           ic[15]);
        }
    }
    if (ni == 0) {
        switch (nd) {
            case 1:
                return reinterpret_cast<std::int64_t (*)(double)>(fn_ptr)(dc[0]);
            case 2:
                return reinterpret_cast<std::int64_t (*)(double, double)>(fn_ptr)(dc[0], dc[1]);
            case 3:
                return reinterpret_cast<std::int64_t (*)(double, double, double)>(fn_ptr)(
                    dc[0], dc[1], dc[2]);
            default:
                return reinterpret_cast<std::int64_t (*)(double, double, double, double, double,
                                                         double, double, double)>(fn_ptr)(
                    dc[0], dc[1], dc[2], dc[3], dc[4], dc[5], dc[6], dc[7]);
        }
    }
    return reinterpret_cast<std::int64_t (*)(
        std::int64_t, std::int64_t, std::int64_t, std::int64_t, std::int64_t, std::int64_t,
        std::int64_t, std::int64_t, std::int64_t, std::int64_t, std::int64_t, std::int64_t,
        std::int64_t, std::int64_t, std::int64_t, std::int64_t, double, double, double, double,
        double, double, double, double)>(fn_ptr)(
        ic[0], ic[1], ic[2], ic[3], ic[4], ic[5], ic[6], ic[7], ic[8], ic[9], ic[10], ic[11],
        ic[12], ic[13], ic[14], ic[15], dc[0], dc[1], dc[2], dc[3], dc[4], dc[5], dc[6], dc[7]);
}
inline double jit_ffi_call_f64(void* fn_ptr, const std::int64_t* ic, int ni, const double* dc,
                               int nd) {
    if (ni == 0) {
        switch (nd) {
            case 0:
                return reinterpret_cast<double (*)()>(fn_ptr)();
            case 1:
                return reinterpret_cast<double (*)(double)>(fn_ptr)(dc[0]);
            case 2:
                return reinterpret_cast<double (*)(double, double)>(fn_ptr)(dc[0], dc[1]);
            case 3:
                return reinterpret_cast<double (*)(double, double, double)>(fn_ptr)(dc[0], dc[1],
                                                                                    dc[2]);
            default:
                return reinterpret_cast<double (*)(double, double, double, double, double, double,
                                                   double, double)>(fn_ptr)(
                    dc[0], dc[1], dc[2], dc[3], dc[4], dc[5], dc[6], dc[7]);
        }
    }
    if (nd == 0) {
        switch (ni) {
            case 1:
                return reinterpret_cast<double (*)(std::int64_t)>(fn_ptr)(ic[0]);
            case 2:
                return reinterpret_cast<double (*)(std::int64_t, std::int64_t)>(fn_ptr)(ic[0],
                                                                                        ic[1]);
            default:
                return reinterpret_cast<double (*)(
                    std::int64_t, std::int64_t, std::int64_t, std::int64_t, std::int64_t,
                    std::int64_t, std::int64_t, std::int64_t, std::int64_t, std::int64_t,
                    std::int64_t, std::int64_t, std::int64_t, std::int64_t, std::int64_t,
                    std::int64_t)>(fn_ptr)(ic[0], ic[1], ic[2], ic[3], ic[4], ic[5], ic[6], ic[7],
                                           ic[8], ic[9], ic[10], ic[11], ic[12], ic[13], ic[14],
                                           ic[15]);
        }
    }
    return reinterpret_cast<double (*)(
        std::int64_t, std::int64_t, std::int64_t, std::int64_t, std::int64_t, std::int64_t,
        std::int64_t, std::int64_t, std::int64_t, std::int64_t, std::int64_t, std::int64_t,
        std::int64_t, std::int64_t, std::int64_t, std::int64_t, double, double, double, double,
        double, double, double, double)>(fn_ptr)(
        ic[0], ic[1], ic[2], ic[3], ic[4], ic[5], ic[6], ic[7], ic[8], ic[9], ic[10], ic[11],
        ic[12], ic[13], ic[14], ic[15], dc[0], dc[1], dc[2], dc[3], dc[4], dc[5], dc[6], dc[7]);
}
// NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
// Slow/general path for jit_ffi_fast_invoke (multi-arg, Float, String, or
// aura_ext). Kept out-of-line so jit_ffi_fast_invoke has no stack arrays,
// no stack canary, and inlines cleanly into aura_jit_call_closure_variadic.
[[gnu::noinline]] bool jit_ffi_fast_invoke_general(const JitFfiFastDesc& slot,
                                                   const void* cur_owner, std::uint32_t seq_before,
                                                   const std::int64_t* args, std::int32_t argc,
                                                   std::int64_t* out) {
    const bool fast_ok = slot.fast_ok.load(std::memory_order_relaxed);
    const void* owner_sh = slot.owner_sh.load(std::memory_order_relaxed);
    void* fn_ptr = slot.fn_ptr.load(std::memory_order_relaxed);
    const int ret_type = slot.ret_type.load(std::memory_order_relaxed);
    const int nargs = slot.nargs.load(std::memory_order_relaxed);
    std::array<int, kJitFfiMaxArgs> arg_types;
    if (nargs >= 0 && nargs <= kJitFfiMaxArgs) {
        auto dst = arg_types.begin();
        auto src = slot.arg_types.begin();
        for (int i = 0; i < nargs; ++i, ++dst, ++src)
            *dst = src->load(std::memory_order_relaxed);
    }
    aura::util::thread_fence(std::memory_order_acquire);
    if (slot.seq.load(std::memory_order_relaxed) != seq_before)
        return false;
    contract_assert((seq_before & 1u) == 0u);
    if (nargs < 0 || nargs > kJitFfiMaxArgs)
        return false;
    if (!fast_ok || owner_sh != cur_owner || fn_ptr == nullptr || nargs != argc)
        return false;
    contract_assert(nargs <= kJitFfiMaxArgs);
    // Issue #5699: pass aura_v words through. No unbox, no second table.
    if (ret_type == 8) {
        if (aura_ext_invoke == nullptr)
            return false;
        // Issue #5903: an error word is the result. Do not enter C.
        // Strings are immediates and are not errors.
        if (args != nullptr && argc > 0) {
            const std::span<const std::int64_t> arg_span(args, static_cast<std::size_t>(argc));
            for (const std::int64_t word : arg_span) {
                const bool error_word =
                    aura::compiler::types::is_ref(word) &&
                    aura::compiler::types::ref_type(word) == aura::compiler::types::RefError &&
                    !aura::compiler::types::is_string_raw_v2(word);
                if (error_word) {
                    *out = word;
                    return true;
                }
            }
        }
        char ignored[64];
        std::int64_t dummy = 0;
        const std::int64_t* argv = args != nullptr ? args : &dummy;
        const auto count = argc > 0 ? static_cast<std::size_t>(argc) : 0;
        return aura_ext_invoke(fn_ptr, argv, count, 1, out, ignored, sizeof ignored) == 0;
    }
    std::array<std::int64_t, kJitFfiMaxInt> ic{};
    std::array<double, kJitFfiMaxSse> dc{};
    // Issue #5994: every String argument needs its own buffer for the whole C
    // call. aura_jit_pool_string returns one TLS copy, so a second String
    // overwrote the first argument (or freed its storage). Allocate this
    // per-call storage only when a String argument is actually present.
    std::optional<std::array<std::string, kJitFfiMaxInt>> string_args;
    int string_index = 0;
    int ni = 0;
    int nd = 0;
    const std::span<const std::int64_t> arg_span(
        args, nargs > 0 && args != nullptr ? static_cast<std::size_t>(nargs) : 0);
    for (int i = 0; i < nargs; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        const int at = arg_types[ui];
        const std::int64_t a = arg_span[ui];
        if (at == 1) { // Int
            if ((static_cast<std::uint64_t>(a) & 1u) != 0u)
                return false; // let fallback produce canonical type error
            ic[static_cast<std::size_t>(ni++)] = a / 2;
        } else if (at == 2) { // Float
            if (aura::compiler::types::is_float_raw_v2(a))
                dc[static_cast<std::size_t>(nd++)] = aura_float_ref(a);
            else if ((static_cast<std::uint64_t>(a) & 1u) == 0u) {
                const std::int64_t unboxed = a / 2;
                dc[static_cast<std::size_t>(nd++)] = static_cast<double>(unboxed);
            } else
                return false;
        } else if (at == 3) { // String
            if (!aura::compiler::types::is_string_raw_v2(a))
                return false;
            const char* pool_text = aura_jit_pool_string(
                static_cast<std::size_t>(aura::compiler::types::string_idx_raw_v2(a)));
            if (pool_text == nullptr)
                return false;
            if (!string_args)
                string_args.emplace();
            auto& arg_buf = (*string_args)[static_cast<std::size_t>(string_index++)];
            arg_buf.assign(pool_text);
            ic[static_cast<std::size_t>(ni++)] = reinterpret_cast<std::int64_t>(arg_buf.c_str());
        } else {
            return false;
        }
    }
    switch (ret_type) {
        case 0: // Void
            (void)jit_ffi_call_i64(fn_ptr, ic.data(), ni, dc.data(), nd);
            *out = aura::compiler::types::kSpecialVoid;
            return true;
        case 1: { // Int
            const std::int64_t rv = jit_ffi_call_i64(fn_ptr, ic.data(), ni, dc.data(), nd);
            if (rv > AURA_FIXNUM_MAX || rv < AURA_FIXNUM_MIN)
                *out = aura_alloc_float(static_cast<double>(rv));
            else
                *out = static_cast<std::int64_t>(static_cast<std::uint64_t>(rv) << 1);
            return true;
        }
        case 2: { // Float
            const double rv = jit_ffi_call_f64(fn_ptr, ic.data(), ni, dc.data(), nd);
            *out = aura_alloc_float(rv);
            return true;
        }
        case 3: { // String
            const std::int64_t raw = jit_ffi_call_i64(fn_ptr, ic.data(), ni, dc.data(), nd);
            const char* s = reinterpret_cast<const char*>(static_cast<std::uintptr_t>(raw));
            *out = s != nullptr ? aura_alloc_string(s) : aura::compiler::types::kSpecialVoid;
            return true;
        }
        default:
            return false;
    }
}

// Lock-free seqlock reader for hot Int/Float/String FFI calls (#5717).
inline bool jit_ffi_fast_invoke(std::uint64_t fidx, const std::int64_t* args, std::int32_t argc,
                                std::int64_t* out) {
    if (fidx >= kJitFfiFastCap || out == nullptr)
        return false;
    contract_assert(fidx < kJitFfiFastCap);
    const void* cur_owner = g_jit_ffi_fast_owner.load(std::memory_order_acquire);
    if (cur_owner == nullptr)
        return false;
    const auto& slot = g_jit_ffi_fast_slots.at(static_cast<std::size_t>(fidx));
    const std::uint32_t s1 = slot.seq.load(std::memory_order_acquire);
    if ((s1 & 1u) != 0u)
        return false;
    // Register-only fast path for 0/1/2-arg Int->Int calls (zero stack arrays,
    // zero stack canary, inlines cleanly into aura_jit_call_closure_variadic).
    const int ret_type = slot.ret_type.load(std::memory_order_relaxed);
    const int nargs = slot.nargs.load(std::memory_order_relaxed);
    if (ret_type == 1 && nargs >= 0 && nargs <= 2 && nargs == argc) {
        const bool fast_ok = slot.fast_ok.load(std::memory_order_relaxed);
        const void* owner_sh = slot.owner_sh.load(std::memory_order_relaxed);
        void* fn_ptr = slot.fn_ptr.load(std::memory_order_relaxed);
        const int at0 = nargs >= 1 ? slot.arg_types[0].load(std::memory_order_relaxed) : 1;
        const int at1 = nargs >= 2 ? slot.arg_types[1].load(std::memory_order_relaxed) : 1;
        aura::util::thread_fence(std::memory_order_acquire);
        if (slot.seq.load(std::memory_order_relaxed) != s1)
            return false;
        contract_assert((s1 & 1u) == 0u);
        if (!fast_ok || owner_sh != cur_owner || fn_ptr == nullptr)
            return false;
        if (at0 == 1 && at1 == 1) {
            std::int64_t ret_val = 0;
            if (nargs == 0) {
                ret_val = reinterpret_cast<std::int64_t (*)()>(fn_ptr)();
            } else if (nargs == 1) {
                const std::span<const std::int64_t> arg_span(args, 1);
                const std::int64_t arg0 = arg_span[0];
                if ((static_cast<std::uint64_t>(arg0) & 1u) != 0u)
                    return false;
                ret_val = reinterpret_cast<std::int64_t (*)(std::int64_t)>(fn_ptr)(arg0 >> 1);
            } else {
                const std::span<const std::int64_t> arg_span(args, 2);
                const std::int64_t arg0 = arg_span[0];
                const std::int64_t arg1 = arg_span[1];
                if (((static_cast<std::uint64_t>(arg0) | static_cast<std::uint64_t>(arg1)) & 1u) !=
                    0u)
                    return false;
                ret_val = reinterpret_cast<std::int64_t (*)(std::int64_t, std::int64_t)>(fn_ptr)(
                    arg0 >> 1, arg1 >> 1);
            }
            if (ret_val > AURA_FIXNUM_MAX || ret_val < AURA_FIXNUM_MIN)
                *out = aura_alloc_float(static_cast<double>(ret_val));
            else
                *out = static_cast<std::int64_t>(static_cast<std::uint64_t>(ret_val) << 1);
            return true;
        }
    }
    return jit_ffi_fast_invoke_general(slot, cur_owner, s1, args, argc, out);
}
} // namespace
// Issue #6347: test seam for the seqlock snapshot contract above.
extern "C" int aura_jit_ffi_fast_invoke_test(std::uint64_t fidx, const std::int64_t* args,
                                             std::int32_t argc, std::int64_t* out) {
    return jit_ffi_fast_invoke(fidx, args, argc, out) ? 1 : 0;
}
namespace {
// Issue #6013 / #6064: JIT string-pool paged storage + per-worker TLAB +
// 64-sharded intern table (zero shared_mutex, lock-free reads).
struct JitStringSlot {
    std::string text;
    std::atomic<std::uint64_t> mint_serial{0};
    std::atomic<std::uint8_t> on_freelist{1};
};
constexpr std::size_t kStrChunkBits = 10; // 1024 slots / chunk
constexpr std::size_t kStrChunkSize = std::size_t{1} << kStrChunkBits;
constexpr std::size_t kStrChunkMask = kStrChunkSize - 1;
constexpr std::size_t kStrMaxChunks = std::size_t{1} << 18;
using JitStringChunk = std::array<JitStringSlot, kStrChunkSize>;
std::array<std::atomic<JitStringChunk*>, kStrMaxChunks> g_string_chunks{};
std::atomic<std::size_t> g_string_pool_size{0};
std::atomic<std::uint64_t> g_string_mint_serial_next{0};
std::atomic<std::uint64_t> g_string_pool_reset_epoch{1};
std::vector<std::size_t> g_string_free_list;
std::atomic<std::uint64_t> g_string_alloc_since_gc{0};
// Issue #6161: JIT string GC polls trigger the evaluator's pair/string
// collection seam, whose cost scales with the live heap. A 4096 stride made
// W2's 2M-live trickle collect ~75 times in 64k string-heavy iterations;
// a 64K stride amortizes that while still bounding dead-string growth.
constexpr std::uint64_t kStringGcStride = 65536;
// Once an incremental GC cycle is already active, advance remaining slices on a
// tighter stride so the cycle completes and sweeps dead JIT/evaluator strings
// before allocation churn snowballs the heap (cross-mode/dist #6013).
constexpr std::uint64_t kStringGcActiveStride = 2048;
std::atomic<std::uint64_t> g_string_gc_next{kStringGcStride};
inline JitStringSlot* jit_string_slot_ptr(std::size_t idx) noexcept {
    const std::size_t chunk_idx = idx >> kStrChunkBits;
    if (chunk_idx >= kStrMaxChunks)
        return nullptr;
    auto* chunk = g_string_chunks.at(chunk_idx).load(std::memory_order_acquire);
    if (chunk == nullptr)
        return nullptr;
    return &chunk->at(idx & kStrChunkMask);
}
inline void jit_string_ensure_chunk_locked(std::size_t idx) {
    const std::size_t chunk_idx = idx >> kStrChunkBits;
    if (chunk_idx >= kStrMaxChunks)
        return;
    if (g_string_chunks.at(chunk_idx).load(std::memory_order_relaxed) == nullptr) {
        auto chunk = std::make_unique<JitStringChunk>();
        g_string_chunks.at(chunk_idx).store(chunk.release(), std::memory_order_release);
    }
}
} // namespace
extern "C" void aura_ext_host_update_jit_owner(const void* owner) noexcept __attribute__((weak));
extern "C" void aura_jit_set_ffi_fast_owner(const void* owner_sh) {
    g_jit_ffi_fast_owner.store(owner_sh, std::memory_order_release);
    // Perf-gate follow-up: prime this thread's implicit ext host binding once per
    // Evaluator owner change instead of resolving/pushing on every ext call.
    if (aura_ext_host_update_jit_owner != nullptr)
        aura_ext_host_update_jit_owner(owner_sh);
}
extern "C" const void* aura_jit_get_ffi_fast_owner() noexcept {
    return g_jit_ffi_fast_owner.load(std::memory_order_acquire);
}
extern "C" void aura_jit_register_ffi_fast_desc(const void* owner_sh, std::uint64_t fidx,
                                                void* fn_ptr, int ret_type, const int* arg_types,
                                                std::size_t nargs) {
    if (fidx >= kJitFfiFastCap || nargs > static_cast<std::size_t>(kJitFfiMaxArgs))
        return;
    // Issue #5699: ret 8 is a tagged aura_ext call (no per-arg unbox).
    bool fast_ok = ret_type == 8 && fn_ptr != nullptr;
    int ni = 0;
    int nd = 0;
    if (ret_type != 8)
        fast_ok = (fn_ptr != nullptr) && (ret_type >= 0 && ret_type <= 3);
    for (std::size_t i = 0; i < nargs && fast_ok && ret_type != 8; ++i) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
        const int at = arg_types[i];
        if (at == 2)
            ++nd;
        else if (at == 1 || at == 3)
            ++ni;
        else
            fast_ok = false;
    }
    if (ni > kJitFfiMaxInt || nd > kJitFfiMaxSse)
        fast_ok = false;
    // Issue #6347: g_jit_ffi_fast_write_mu is the single-writer lock; the
    // release fence after the odd publish orders the subsequent relaxed
    // payload stores on weak memory.
    std::scoped_lock lock(g_jit_ffi_fast_write_mu);
    auto& slot = g_jit_ffi_fast_slots[static_cast<std::size_t>(fidx)];
    const std::uint32_t s = slot.seq.load(std::memory_order_relaxed);
    contract_assert((s & 1u) == 0u);
    slot.seq.store(s + 1u, std::memory_order_release);
    aura::util::thread_fence(std::memory_order_release);
    slot.owner_sh.store(owner_sh, std::memory_order_relaxed);
    slot.fn_ptr.store(fn_ptr, std::memory_order_relaxed);
    slot.ret_type.store(ret_type, std::memory_order_relaxed);
    slot.nargs.store(static_cast<int>(nargs), std::memory_order_relaxed);
    for (std::size_t i = 0; i < nargs; ++i) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
        slot.arg_types[i].store(arg_types != nullptr ? arg_types[i] : 0, std::memory_order_relaxed);
    }
    slot.fast_ok.store(fast_ok, std::memory_order_relaxed);
    slot.seq.store(s + 2u, std::memory_order_release);
}
namespace {
constexpr std::uint64_t kIrBridgeIndexMask = aura::compiler::types::kClosureIdHighBit - 1;
inline bool is_ir_bridge_cell(std::int64_t value) noexcept {
    return aura::compiler::types::is_ref(value) &&
           aura::compiler::types::ref_type(value) == aura::compiler::types::RefCell &&
           (aura::compiler::types::ref_index(value) & aura::compiler::types::kClosureIdHighBit) !=
               0;
}
inline std::int64_t decode_jit_closure_id(std::int64_t closure_id) noexcept {
    if (closure_id >= 0 && aura::compiler::types::is_ref(closure_id) &&
        aura::compiler::types::ref_type(closure_id) == aura::compiler::types::RefClosure) {
        const auto idx = aura::compiler::types::ref_index(closure_id);
        if (aura::compiler::types::is_jit_closure_id(idx))
            return static_cast<std::int64_t>(aura::compiler::types::jit_closure_id_index(idx));
    }
    return closure_id;
}
inline bool is_ir_bridge_closure(std::int64_t value) noexcept {
    return aura::compiler::types::is_ref(value) &&
           aura::compiler::types::ref_type(value) == aura::compiler::types::RefClosure &&
           (aura::compiler::types::ref_index(value) & aura::compiler::types::kClosureIdHighBit) !=
               0;
}
// A value the interpreter hands to native code: cells keep the bridge bit
// so a later native CellGet routes back to the interpreter; everything else
// (pairs, closures, strings, …) is already in a shared namespace.
inline std::int64_t rebase_ir_cell_out(std::int64_t value) noexcept {
    if (is_ir_bridge_cell(value))
        return value;
    if (aura::compiler::types::is_ref(value) &&
        aura::compiler::types::ref_type(value) == aura::compiler::types::RefCell)
        return aura::compiler::types::make_ref(aura::compiler::types::RefCell,
                                               aura::compiler::types::kClosureIdHighBit |
                                                   aura::compiler::types::ref_index(value));
    return value;
}
// A value native code hands back to the interpreter: strip the bridge bit
// so the interpreter's cell_heap_ index is valid again.
inline std::int64_t unbase_ir_cell_in(std::int64_t value) noexcept {
    if (is_ir_bridge_cell(value))
        return aura::compiler::types::make_ref(aura::compiler::types::RefCell,
                                               aura::compiler::types::ref_index(value) &
                                                   kIrBridgeIndexMask);
    return value;
}
} // namespace
// Forward decls for symbols defined in aura_jit_bridge.cpp (extern "C").
// Issue #2637 anon / residual sync remount counters.
extern "C" void aura_bump_live_closure_sync_remount_anon_totals(std::uint64_t ok,
                                                                std::uint64_t fail);
// Issue #2691: captured-only anon sync remount counters (sid==0 && has env/linear).
// Distinct counters so Agents can distinguish "must remount" (captured) from
// "touch-time policy" (pure anon, no captures).
extern "C" void aura_bump_live_closure_sync_remount_anon_captured_totals(std::uint64_t ok,
                                                                         std::uint64_t fail);
// Issue #2850: bounded pure-anon sync remount counters (sid==0 && !captures).
extern "C" void aura_bump_live_closure_sync_remount_pure_anon_totals(std::uint64_t ok,
                                                                     std::uint64_t skip_budget);
// Issue #2950: pure-anon bg queue counter bumps (strong in bridge; weak no-op).
extern "C" void aura_bump_pure_anon_bg_totals(std::uint64_t enqueue, std::uint64_t drain_ok,
                                              std::uint64_t drain_fail, std::uint64_t overflow);
// Issue #3024: production overflow MustDeopt (additive; existing overflow
// counter unchanged). Soft / Off never bump this.
extern "C" void aura_bump_pure_anon_bg_overflow_must_deopt_total(std::uint64_t n);
// Issue #2928: residual round-robin remount counters (outside reemit-success).
extern "C" void aura_bump_residual_remount_totals(std::uint64_t ok, std::uint64_t budget_skip);
// Issue #2977: prefer-path counters (force_jit / last_success coverage).
extern "C" void aura_bump_residual_remount_prefer_totals(std::uint64_t enter, std::uint64_t hit);
// Issue #2978: reemit-success sync covered-named remount counters.
extern "C" void aura_bump_reemit_success_sync_covered_remount_totals(std::uint64_t ok,
                                                                     std::uint64_t fail,
                                                                     std::uint64_t cap_hit);
// Issue #2977: force_jit + last_success masks (HotUpdateRegistry C ABI).
extern "C" std::uint64_t aura_hot_update_force_jit_regions_mask(void);
extern "C" std::uint64_t aura_hot_update_last_reemit_success_region_mask(void);
// Issue #3229: hashed-name define-id side set (skip peer remount).
extern "C" int aura_hot_update_relower_success_define_active(void);
extern "C" int aura_hot_update_relower_success_covers_define(std::uint32_t id);
// Issue #2638 residual sid=0 cap-hit counter.
extern "C" void aura_bump_live_closure_residual_cap_hit_total(std::uint64_t n);
// Issue #2928: storm / throttle gates (production in hot_update_registry.cpp).
extern "C" std::uint8_t aura_hot_update_current_storm_level(void);
extern "C" int aura_hot_update_should_throttle_reemit(void);
// Issue #3812: hard ceiling + critical-bypass covered remount policy.
extern "C" int aura_hot_update_hard_storm_active(void);
extern "C" int aura_hot_update_allow_critical_bypass_sync_covered_remount(void);
extern "C" int aura_hot_update_critical_bypass_remount_armed(void);
// Issue #3342: residual tick / budget (defined later in this TU).
extern "C" std::uint64_t aura_residual_remount_budget_default() noexcept;
extern "C" void aura_residual_live_closure_remount_tick(std::uint64_t budget);
// Process-global aot_metrics getter (defined in aura_jit_bridge.cpp; the
// file-static aot_metrics() accessor there is not externally visible).
extern "C" void* aura_get_aot_metrics(void);
// Issue #3503: capture remount success must consult dual-fresh before
// clearing MustDeopt (declared in aura_jit_bridge.h; 3-arg form).
extern "C" bool aura_is_jit_closure_fresh(std::uint64_t captured_bridge_epoch,
                                          std::uint64_t captured_defuse_or_env_version,
                                          std::uint64_t captured_table_epoch);
// ═══════════════════════════════════════════════════════════════════════════
// Issue #173: stable-id type aliases (Phase 2 of #145 workstream 2)
// ═══════════════════════════════════════════════════════════════════════════
//
// PairId / CellId / StringId are the canonical index types for
// the runtime heaps. They're `uint32_t` (vs the previous
// implicit int64_t from vector::size()) for two reasons:
//   1. Smaller, denser encoding (32 bits covers 4B entries)
//   2. Explicit type: a PairId cannot be confused with a
//      CellId or a StringId, catching bugs at compile time
//
// The id is currently a vector index (g_pair_slots[id], etc.).
// Future work (remap table or generation stamp) will decouple
// the id from the storage location so reallocation doesn't
// invalidate cached ids. The aliases are the first step —
// establish the type system that the rest of the migration
// will build on.
using PairId = unsigned int;
using CellId = unsigned int;
using StringId = unsigned int;
inline constexpr PairId NULL_PAIR_ID = static_cast<PairId>(~0ULL);
inline constexpr CellId NULL_CELL_ID = static_cast<CellId>(~0ULL);
inline constexpr StringId NULL_STRING_ID = static_cast<StringId>(~0ULL);
//
// ═══════════════════════════════════════════════════════════════════════════
// Issue #157 — workspace_mtx_ bypass in JIT runtime bridges
// ═══════════════════════════════════════════════════════════════════════════
//
// The functions in this file are called from JIT-compiled code (aura_jit.cpp)
// and operate on shared heap structures (g_pair_slots, g_hash_tables,
// g_owned_pair_slots_, g_prim_dispatcher, etc.) WITHOUT acquiring
// Evaluator::workspace_mtx_ or checking defuse_version_. The high-level
// evaluator primitives (mutate:*, set-code, eval-current) DO acquire the
// lock + yield, but the JIT bypasses the protocol when calling these
// runtime bridges from specialized L2 paths (OpCar/OpCdr/OpMakePair with
// SHAPE_PAIR) or from inlined hash ops (OpHashRef/OpHashSet).
//
// This file uses `// Issue #157:` markers on every bypass site. The full
// inventory + phased fix plan lives in
//   Issue #157 (archived: git tag docs-archive-pre-2026-06)
// Phase 0 (this commit): inventory + telemetry counter, no behavior change.
// Phase 1+: wrap each site with workspace_mtx_ acquire/release or add
// defuse_version_ checks.
//
// ═══════════════════════════════════════════════════════════════════════════
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <ranges>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set> // Issue #2092: stable_id_set for remap
#include <array>
#include <vector>
#include <algorithm> // std::min (float-pool release)
#include <cstring>
#include <new>
#include <atomic>
#include "core/cpp26_contract_stats.h"
#include <chrono>
#include <mutex>
#include <shared_mutex>
#include <unwind.h>
#include <dlfcn.h>
#include <link.h>
#include "runtime_shared.h"
#include "value_tags.h"      // Issue #181 Cycle 2: v2 string encoding helpers
#include "hash_meta.h"       // Issue #908: kEmptySlot
#include "aura_jit_bridge.h" // Issue #1508: dual-check helpers
#include "core/transparent_string_hash.hh" // C++20 heterogeneous-lookup hash for std::unordered_map<std::string, V>
#include "core/ownership.hh" // #4936 c_alloc / c_free
// ── TL Arena (thread-local bump allocator) ────────────────────
// Issue #1359: 1MB default (was 64MB), graceful OOM, env override.
// g_tl_arena SSOT definition: tl_arena_tls.cpp (libaura_tl_arena.so).
// Do not re-define here — multi-SO issue tests would get split TLS.
static std::atomic<uint64_t> g_tl_arena_oom_total{0}; // NOLINT(misc-use-anonymous-namespace)
// Resolve initial capacity: non-zero capacity wins; else env AURA_TL_ARENA_INITIAL_MB
// (1..1024) or TLarena::kDefaultCapacity (1MB).
static size_t tl_arena_resolve_capacity(size_t capacity) { // NOLINT(misc-use-anonymous-namespace)
    if (capacity != 0)
        return capacity;
    if (const char* env = ::aura::config::raw(::aura::config::Key::AURA_TL_ARENA_INITIAL_MB)) {
        char* end = nullptr;
        const long mb = std::strtol(env, &end, 10);
        if (end != env && mb > 0 && mb <= ::aura::scale::kOneK)
            return static_cast<size_t>(mb) * 1024u * 1024u;
    }
    return TLarena::kDefaultCapacity;
}
extern "C" size_t aura_tl_arena_default_capacity() {
    return TLarena::kDefaultCapacity;
}
extern "C" uint64_t aura_tl_arena_oom_total() {
    return g_tl_arena_oom_total.load(std::memory_order_relaxed);
}
bool tl_arena_init(TLarena* arena) {
    if (arena == nullptr)
        return false;
    // Issue #5518: re-init discards the bump region, so any scoped pair ids
    // chained there die with it.
    aura_pair_scope_release_to(arena, nullptr);
    arena->capacity = tl_arena_resolve_capacity(arena->capacity);
    if (arena->base == nullptr) {
        arena->base = static_cast<uint8_t*>(::aura::core::c_alloc(arena->capacity));
        if (arena->base == nullptr) {
            std::fprintf(stderr, "tl_arena: alloc %zu failed\n", arena->capacity);
            ++g_tl_arena_oom_total;
            // Issue #1359: no exit(1) — leave base null for graceful fail
            return false;
        }
    }
    arena->offset = 0;
    arena->mark_depth = 0;
    return true;
}
void tl_arena_destroy(TLarena* arena) {
    if (!arena)
        return;
    // Issue #5518: the rec chain lives in the arena being freed.
    aura_pair_scope_release_to(arena, nullptr);
    ::aura::core::c_free(arena->base);
    arena->base = nullptr;
    arena->offset = 0;
    arena->mark_depth = 0;
    // Keep capacity so re-init reuses the same policy size (or 0 → resolve again).
}
void tl_arena_reset(TLarena* arena) {
    if (!arena)
        return;
    // Issue #5518: everything the arena minted dies with the reset.
    aura_pair_scope_release_to(arena, nullptr);
    arena->offset = 0;
    arena->mark_depth = 0;
}
void* tl_arena_alloc(TLarena* arena, size_t size, size_t align) {
    if (!arena)
        return nullptr;
    if (size == 0)
        size = 1;
    if (align == 0)
        align = 1;
    // Lazy init for threads that never called tl_arena_init (fiber workers).
    if (!arena->base) {
        if (!tl_arena_init(arena))
            return nullptr;
    }
    const size_t aligned = (arena->offset + align - 1) & ~(align - 1);
    const size_t needed = aligned + size;
    if (needed > arena->capacity) {
        // Double until large enough (preserves growth; handles size > 2×cap).
        size_t new_cap = arena->capacity ? arena->capacity : TLarena::kDefaultCapacity;
        while (new_cap < needed) {
            if (new_cap > (std::numeric_limits<size_t>::max() / 2)) {
                std::fprintf(stderr, "tl_arena: overflow\n");
                ++g_tl_arena_oom_total;
                return nullptr;
            }
            new_cap *= 2;
        }
        uint8_t* new_base = static_cast<uint8_t*>(::aura::core::c_realloc(arena->base, new_cap));
        if (!new_base) {
            std::fprintf(stderr, "tl_arena: overflow\n");
            ++g_tl_arena_oom_total;
            return nullptr;
        }
        arena->base = new_base;
        arena->capacity = new_cap;
    }
    // Issue #3265: reuse aligned (realloc preserves offset).
    void* ptr = arena->base + aligned;
    arena->offset = aligned + size;
    return ptr;
}
void tl_arena_push(TLarena* arena) {
    // Issue #3265: external mark stack (not arena memory).
    if (!arena)
        return;
    if (!arena->base) {
        if (!tl_arena_init(arena))
            return;
    }
    if (arena->mark_depth >= TLarena::kMaxMarks) {
        const bool hard = aura::compiler::typed_audit::production_defaults_active() ||
                          aura::compiler::typed_audit::get_strategy() ==
                              aura::compiler::typed_audit::AuditStrategy::Full;
        if (hard)
            contract_assert(false);
        return;
    }
    // Issue #5518: save the scoped-pair watermark next to the bump mark.
    // mark_depth is bounded by kMaxMarks above; the index is a cursor.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index)
    arena->pair_rec_marks[arena->mark_depth] = arena->pair_rec_head;
    arena->marks[arena->mark_depth++] = arena->offset;
}
void tl_arena_pop(TLarena* arena) {
    // Issue #3265: restore from marks[], not arena memory.
    if (!arena || !arena->base)
        return;
    if (arena->mark_depth == 0) {
        const bool hard = aura::compiler::typed_audit::production_defaults_active() ||
                          aura::compiler::typed_audit::get_strategy() ==
                              aura::compiler::typed_audit::AuditStrategy::Full;
        if (hard)
            contract_assert(false);
        return; // Soft: unmatched pop is a no-op (do not scramble offset)
    }
    const unsigned depth = arena->mark_depth - 1;
    // Issue #5518: release scoped pair ids before the offset rewind.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index)
    aura_pair_scope_release_to(arena, arena->pair_rec_marks[depth]);
    arena->offset = arena->marks[--arena->mark_depth];
}
// ── Arena flag ──
// Definition: runtime_ssot.cpp (libaura_tl_arena.so) — do not re-define here
// (x86_64 load-time resolve of data symbols from later DSOs fails).
// ── Issue #157 Phase 0: bypass telemetry ──
// Counts every entry into a runtime bridge that currently bypasses
// workspace_mtx_ + defuse_version_. Single-threaded execution should
// see steady non-zero growth (proves bridges are being called). Multi-
// fiber stress with locks wrapped (Phase 1+) should see additional
// lock-acquire counters but bypass count remains 1:1 with bridge calls
// (locks are taken, not bypassed). Exposed via aura_bypass_count() for
// future jit:metrics observability (#157 AC: "jit:metrics can report
// mutation protocol violations avoided").
static std::atomic<uint64_t> g_workspace_mtx_bypass_count{
    0}; // NOLINT(misc-use-anonymous-namespace)
extern "C" uint64_t aura_bypass_count() {
    return g_workspace_mtx_bypass_count.load(std::memory_order_relaxed);
}
extern "C" void aura_bypass_count_reset() {
    g_workspace_mtx_bypass_count.store(0, std::memory_order_relaxed);
}
// ═══════════════════════════════════════════════════════════════════════════
// Issue #157 Phase 1b: version-check fastpath telemetry.
//
// The JIT emits, at each L2 SHAPE_PAIR use site, a defuse_version_
// check + deopt branch: on version match, the unchecked (no-lock)
// path is taken; on mismatch, the slow (with-lock) path. This counter
// tracks how many L2 uses took the fast path (vs the slow path
// exposed via aura_deopt_count). In single-threaded code, this should
// dominate; in multi-fiber with concurrent mutate, the deopt count
// should be non-zero.
//
static std::atomic<uint64_t> g_workspace_unchecked_fastpath_count{0};
static std::atomic<uint64_t> g_workspace_deopt_count{0};
// Issue #1710: unchecked pair access fell back to bounds-safe path
// (OOB id, null slot, or defuse drift when L2 stamp is set).
static std::atomic<uint64_t> g_unchecked_pair_fallback_total{0};
// TLS stamp set by JIT L2 entry (optional). UINT64_MAX = unset.
static thread_local std::uint64_t g_tls_pair_l2_defuse_stamp = UINT64_MAX;
// Issue #1610: JIT MacroIntroduced hygiene policy counters.
// consults = lower() saw source_marker==MacroIntroduced;
// deopt = dirty+MacroIntroduced forced deopt (or explicit hygiene deopt).
static std::atomic<uint64_t> g_jit_macro_hygiene_consults{0};
static std::atomic<uint64_t> g_jit_macro_introduced_deopt{0};
// Issue #1610: IR lowering stamp counters (shared with query:ir-hygiene-stats).
static std::atomic<uint64_t> g_hygiene_ir_macro_marker_total{0};
static std::atomic<uint64_t> g_hygiene_ir_provenance_stamped_total{0};
// Issue #2764: ancestor MacroIntroduced propagation during emit().
static std::atomic<uint64_t> g_hygiene_ir_ancestor_propagation_total{0};
// Issue #2100: deopt round-trip MacroIntroduced coverage.
// preserved = deopt/restore kept marker+provenance (side-table or AST restamp);
// lost = expected MacroIntroduced but metadata missing after deopt.
static std::atomic<uint64_t> g_jit_macro_introduced_preserved_total{0};
static std::atomic<uint64_t> g_jit_macro_introduced_lost_total{0};
// Issue #2764: multi-eval denseness / rebind loops — marker still
// present after repeated eval-current (complements #2736).
static std::atomic<uint64_t> g_multi_eval_macro_marker_preserved_total{0};
// Optional service hook: re-apply IR MacroIntroduced attrs onto workspace AST
// after deopt (registered by CompilerService). Returns nodes restored.
using MacroDeoptRestoreFn = std::uint64_t (*)() noexcept;
static std::atomic<MacroDeoptRestoreFn> g_macro_deopt_restore_fn{nullptr};
// Issue #2022: native MacroIntroduced side-table — survives after JIT/AOT
// so deopt / mutate / provenance-blame can still distinguish macro-origin
// functions once native code is live. Parallel to AOT func table (4096).
// Non-macro path never writes (source_marker stays 0) — zero hot-path cost.
static constexpr unsigned kJitMacroMarkerSlots = 4096;
// Issue #3265: atomic side-table — stamp/deopt/reset must not race.
static std::atomic<std::uint8_t> g_jit_fn_source_marker[kJitMacroMarkerSlots]{};
static std::atomic<std::uint32_t> g_jit_fn_provenance[kJitMacroMarkerSlots]{};
// Stamp count = how many times a MacroIntroduced tag was preserved into
// native metadata (compile or register). Live count = slots currently
// holding marker==1. Recoverable = slots with marker==1 and provenance!=0.
static std::atomic<uint64_t> g_jit_native_marker_preserved_total{0};
// Issue #2238: alloc-time / set_name-time policy knob for anonymous
// AOT-bound closures. Default 0 = permissive (today's behavior;
// legacy sid=0 + empty name still allowed, falls back to MustDeopt
// gate at call time). 1 = strict (set_name-time check flags
// anonymous AOT-bound closures as MustDeopt immediately so the
// next call is interpreter-only; no native pointer install).
// Production default for Strict / multi-tenant: ON. Test default:
// OFF (legacy tests use the permissive path).
static std::atomic<uint64_t> g_require_stable_id_for_aot{0};
// Issue #2238: counter — bumps each time the policy rejects an
// anonymous closure. Exposed via aura_anonymous_aot_reject_total_v_read()
// and via query:closure-stats `anonymous-aot-reject-total` key.
static std::atomic<uint64_t> g_anonymous_aot_reject_total{0};
static std::atomic<uint64_t> g_jit_live_macro_fn_count{0};
static std::atomic<uint64_t> g_jit_macro_provenance_recoverable_total{0};
// Issue #157 Phase 1c: in-LLVM-callable deopt counter. The JIT
// emits a call to this at the start of every deopt basic block
// (bb_slow in OpCar/OpCdr SHAPE_PAIR lowering) so the deopt
// counter is incremented on the hot path. The external accessor
// `aura_deopt_count()` reads g_workspace_deopt_count for
// telemetry; this is the write side that the JIT calls into.
// Issue #2014: feed HotUpdateRegistry deopt-storm window (weak-safe C API).
extern "C" void aura_hot_update_note_deopt(void);
extern "C" void aura_deopt_inc() {
    g_workspace_deopt_count.fetch_add(1, std::memory_order_relaxed);
    // Dual-check correctness path unchanged; registry only observes rate
    // for recovery throttling / storm detection (#2014).
    aura_hot_update_note_deopt();
}
extern "C" uint64_t aura_unchecked_fastpath_count() {
    return g_workspace_unchecked_fastpath_count.load(std::memory_order_relaxed);
}
extern "C" uint64_t aura_deopt_count() {
    return g_workspace_deopt_count.load(std::memory_order_relaxed);
}
// Issue #1710: JIT L2 may stamp the defuse version seen at entry; unchecked
// pair access compares against live aura_get_defuse_version() for drift.
extern "C" void aura_pair_l2_stamp_defuse(std::uint64_t version) {
    g_tls_pair_l2_defuse_stamp = version;
}
extern "C" void aura_pair_l2_clear_defuse_stamp(void) {
    g_tls_pair_l2_defuse_stamp = UINT64_MAX;
}
extern "C" uint64_t aura_unchecked_pair_fallback_total() {
    return g_unchecked_pair_fallback_total.load(std::memory_order_relaxed);
}
// Issue #1610: compile-time / lower-path hygiene observability (not LLVM symbols).
extern "C" void aura_jit_macro_hygiene_consult_inc() {
    g_jit_macro_hygiene_consults.fetch_add(1, std::memory_order_relaxed);
}
extern "C" void aura_jit_macro_introduced_deopt_inc() {
    g_jit_macro_introduced_deopt.fetch_add(1, std::memory_order_relaxed);
    // Issue #2100: after MacroIntroduced deopt, re-apply IR attrs onto AST
    // via CompilerService hook so Agents still see is_macro_introduced.
    if (auto* fn = g_macro_deopt_restore_fn.load(std::memory_order_acquire))
        (void)fn();
}
extern "C" uint64_t aura_jit_macro_hygiene_consults() {
    return g_jit_macro_hygiene_consults.load(std::memory_order_relaxed);
}
extern "C" uint64_t aura_jit_macro_introduced_deopt() {
    return g_jit_macro_introduced_deopt.load(std::memory_order_relaxed);
}
// Issue #3475: production / Full fail-closed for MacroIntroduced native.
// Soft/Off keep consult + dirty-only deopt (this returns 0).
extern "C" int aura_macro_hygiene_production_fail_closed(void) noexcept {
    using aura::compiler::typed_audit::AuditStrategy;
    using aura::compiler::typed_audit::get_strategy;
    using aura::compiler::typed_audit::production_defaults_active;
    return (production_defaults_active() || get_strategy() == AuditStrategy::Full) ? 1 : 0;
}
// Issue #2100: register/unregister service-side AST restore after deopt.
extern "C" void aura_jit_set_macro_deopt_restore_fn(std::uint64_t (*fn)() noexcept) {
    g_macro_deopt_restore_fn.store(fn, std::memory_order_release);
}
// Issue #2293: linear pin/unpin runtime bridges for the AOT JIT
// path. The JIT lowering in aura_jit.cpp emits direct CreateCall to
// these symbols at OpLinearWrap (pin) / OpMoveOp + OpDropOp
// (unpin). The bridges are thin forwarders into
// aura::core::lifetime::{pin,unpin}_linear_root so the
// verify_linear_pins_under_moving_compact check (called from the
// Moving densify fail-closed contract) sees live linear roots
// registered from the AOT JIT path, not just the runtime-side
// registry fed by set_linear_ownership_state.
//
// AC3 zero-cost preserved: the underlying inline pin_linear_root /
// unpin_linear_root early-return when the obj is null (no atomic
// bump, no registry lock acquired). The JIT emit sites only call
// the bridges with a non-null wrapped value (the loaded value
// from inst.ops[1] for OpLinearWrap, etc.), so the AC3 zero-cost
// is preserved for the runtime-side-only call path; the JIT
// call sites always go through to the registry.
//
// The i64 payload is reinterpret_cast to void* via uintptr_t to
// match the lifetime_pin module's void*-keyed registry. The same
// trick is used by drop_pair / drop_cell / drop_closure for the
// pair/cell/closure raw pointer handling.
extern "C" void aura_jit_pin_linear_root(std::uint64_t obj_id) noexcept {
    aura::core::lifetime::pin_linear_root(aura::compiler::ptr_from_i64(obj_id));
}
extern "C" void aura_jit_unpin_linear_root(std::uint64_t obj_id) noexcept {
    aura::core::lifetime::unpin_linear_root(aura::compiler::ptr_from_i64(obj_id));
}
// Issue #2100: note deopt round-trip for a func_id side-table entry.
// If marker still MacroIntroduced (1) after deopt → preserved; else lost.
// Does NOT clear the side-table (deopt must retain metadata for Agent blame).
extern "C" void aura_jit_note_macro_deopt_roundtrip(int64_t func_id) {
    if (func_id < 0) {
        g_jit_macro_introduced_lost_total.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const auto idx = static_cast<unsigned>(func_id);
    if (idx >= kJitMacroMarkerSlots) {
        g_jit_macro_introduced_lost_total.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (g_jit_fn_source_marker[idx].load(std::memory_order_acquire) == 1) {
        g_jit_macro_introduced_preserved_total.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    g_jit_macro_introduced_lost_total.fetch_add(1, std::memory_order_relaxed);
}
extern "C" void aura_jit_macro_introduced_preserved_inc(uint64_t n) {
    if (n)
        g_jit_macro_introduced_preserved_total.fetch_add(n, std::memory_order_relaxed);
}
extern "C" void aura_jit_macro_introduced_lost_inc(uint64_t n) {
    if (n)
        g_jit_macro_introduced_lost_total.fetch_add(n, std::memory_order_relaxed);
}
extern "C" uint64_t aura_jit_macro_introduced_preserved_total() {
    return g_jit_macro_introduced_preserved_total.load(std::memory_order_relaxed);
}
extern "C" uint64_t aura_jit_macro_introduced_lost_total() {
    return g_jit_macro_introduced_lost_total.load(std::memory_order_relaxed);
}
// Issue #1610: IR lowering MacroIntroduced / provenance stamp counters.
extern "C" void aura_hygiene_ir_macro_marker_inc() {
    g_hygiene_ir_macro_marker_total.fetch_add(1, std::memory_order_relaxed);
}
// Issue #2764: ancestor walk stamped MacroIntroduced onto a User child.
extern "C" void aura_hygiene_ir_ancestor_propagation_inc() {
    g_hygiene_ir_ancestor_propagation_total.fetch_add(1, std::memory_order_relaxed);
}
extern "C" uint64_t aura_hygiene_ir_ancestor_propagation_total() {
    return g_hygiene_ir_ancestor_propagation_total.load(std::memory_order_relaxed);
}
// Issue #2764: multi-eval denseness sample — Agent monitors that
// MacroIntroduced survives rebind / multi-eval loops.
extern "C" void aura_multi_eval_macro_marker_preserved_inc(uint64_t n) {
    g_multi_eval_macro_marker_preserved_total.fetch_add(n, std::memory_order_relaxed);
}
extern "C" uint64_t aura_multi_eval_macro_marker_preserved_total() {
    return g_multi_eval_macro_marker_preserved_total.load(std::memory_order_relaxed);
}
extern "C" void aura_hygiene_ir_provenance_stamped_inc() {
    g_hygiene_ir_provenance_stamped_total.fetch_add(1, std::memory_order_relaxed);
}
extern "C" uint64_t aura_hygiene_ir_macro_marker_total() {
    return g_hygiene_ir_macro_marker_total.load(std::memory_order_relaxed);
}
extern "C" uint64_t aura_hygiene_ir_provenance_stamped_total() {
    return g_hygiene_ir_provenance_stamped_total.load(std::memory_order_relaxed);
}
// Issue #2022: stamp MacroIntroduced into native side-table by IR func_id.
// Safe no-op for out-of-range ids and for marker==0 (non-macro path).
// When upgrading 0→1, live_macro_fn_count increments; provenance!=0 bumps
// recoverable. Re-stamp with same marker is idempotent for live count.
extern "C" void aura_jit_stamp_fn_macro_marker(int64_t func_id, uint8_t marker,
                                               uint32_t provenance) {
    if (func_id < 0)
        return;
    const auto idx = static_cast<unsigned>(func_id);
    if (idx >= kJitMacroMarkerSlots)
        return;
    uint8_t prev = g_jit_fn_source_marker[idx].load(std::memory_order_relaxed);
    if (marker == 0) {
        // Explicit clear (rare — invalidate). CAS so a concurrent stamp
        // cannot lose the reset / double-decrement live count.
        if (prev == 1) {
            if (g_jit_fn_source_marker[idx].compare_exchange_strong(
                    prev, 0, std::memory_order_release, std::memory_order_relaxed)) {
                const auto p = g_jit_fn_provenance[idx].exchange(0, std::memory_order_relaxed);
                g_jit_live_macro_fn_count.fetch_sub(1, std::memory_order_relaxed);
                if (p != 0)
                    g_jit_macro_provenance_recoverable_total.fetch_sub(1,
                                                                       std::memory_order_relaxed);
            }
        } else {
            g_jit_fn_source_marker[idx].store(0, std::memory_order_relaxed);
            g_jit_fn_provenance[idx].store(0, std::memory_order_relaxed);
        }
        return;
    }
    // Publish provenance first; release-CAS marker so acquire readers see both.
    if (provenance != 0)
        g_jit_fn_provenance[idx].store(provenance, std::memory_order_relaxed);
    else if (g_jit_fn_provenance[idx].load(std::memory_order_relaxed) == 0 && marker == 1) {
        // Weak fallback: func_id itself so blame never loses origin entirely.
        g_jit_fn_provenance[idx].store(static_cast<uint32_t>(func_id == 0 ? 1 : func_id),
                                       std::memory_order_relaxed);
    }
    while (!g_jit_fn_source_marker[idx].compare_exchange_weak(
        prev, marker, std::memory_order_release, std::memory_order_relaxed)) {
    }
    g_jit_native_marker_preserved_total.fetch_add(1, std::memory_order_relaxed);
    if (prev != 1 && marker == 1) {
        g_jit_live_macro_fn_count.fetch_add(1, std::memory_order_relaxed);
        if (g_jit_fn_provenance[idx].load(std::memory_order_relaxed) != 0)
            g_jit_macro_provenance_recoverable_total.fetch_add(1, std::memory_order_relaxed);
    } else if (prev == 1 && marker == 1 && provenance != 0) {
        (void)0;
    }
}
extern "C" uint8_t aura_jit_fn_source_marker(int64_t func_id) {
    if (func_id < 0)
        return 0;
    const auto idx = static_cast<unsigned>(func_id);
    if (idx >= kJitMacroMarkerSlots)
        return 0;
    return g_jit_fn_source_marker[idx].load(std::memory_order_acquire);
}
extern "C" uint32_t aura_jit_fn_provenance(int64_t func_id) {
    if (func_id < 0)
        return 0;
    const auto idx = static_cast<unsigned>(func_id);
    if (idx >= kJitMacroMarkerSlots)
        return 0;
    return g_jit_fn_provenance[idx].load(std::memory_order_acquire);
}
extern "C" uint64_t aura_jit_native_marker_preserved_total() {
    return g_jit_native_marker_preserved_total.load(std::memory_order_relaxed);
}
extern "C" uint64_t aura_jit_live_macro_fn_count() {
    return g_jit_live_macro_fn_count.load(std::memory_order_relaxed);
}
extern "C" uint64_t aura_jit_macro_provenance_recoverable_total() {
    return g_jit_macro_provenance_recoverable_total.load(std::memory_order_relaxed);
}
// Issue #2022: note a MacroIntroduced preserve on the JIT compile path
// when no IR func_id is available yet (name-keyed FnTracker holds the
// per-function tag). Only bumps global observability counters — does not
// write the func_id side-table (avoids colliding with real AOT ids).
extern "C" void aura_jit_note_native_macro_preserved(uint8_t marker, uint32_t provenance) {
    if (marker != 1)
        return;
    g_jit_native_marker_preserved_total.fetch_add(1, std::memory_order_relaxed);
    g_jit_live_macro_fn_count.fetch_add(1, std::memory_order_relaxed);
    if (provenance != 0)
        g_jit_macro_provenance_recoverable_total.fetch_add(1, std::memory_order_relaxed);
}
// Issue #2238: alloc-time / set_name-time policy setter + getter +
// env resolver + counter reader. Default value = 0 (permissive for
// tests). Production sets via aura_set_require_stable_id_for_aot(1)
// or env AURA_REQUIRE_STABLE_ID_FOR_AOT=1.
extern "C" void aura_set_require_stable_id_for_aot(int mode) noexcept {
    g_require_stable_id_for_aot.store(mode != 0 ? 1 : 0, std::memory_order_relaxed);
}
extern "C" int aura_get_require_stable_id_for_aot(void) noexcept {
    return static_cast<int>(g_require_stable_id_for_aot.load(std::memory_order_relaxed));
}
// Issue #2238: env resolver for AURA_REQUIRE_STABLE_ID_FOR_AOT.
// Reads at call time (no global cache) so runtime hosts can change
// the env without restarting. Accepts: "1"/"on"/"true"/"yes" → 1;
// "0"/"off"/"false"/"no" → 0. Invalid values fall back to 0
// (preserves backwards compat with a typo). Case-insensitive
// comparison via inline fold-comparison (avoid POSIX strcasecmp
// dependency for portability).
extern "C" void aura_apply_require_stable_id_for_aot_env(void) noexcept {
    const char* env = ::aura::config::raw(::aura::config::Key::AURA_REQUIRE_STABLE_ID_FOR_AOT);
    int mode = 0;
    if (env != nullptr && env[0] != '\0') {
        const auto ieq = [](const char* a, const char* b) -> bool {
            for (; *a && *b; ++a, ++b) {
                const char ca = (*a >= 'A' && *a <= 'Z') ? static_cast<char>(*a + ('a' - 'A')) : *a;
                const char cb = (*b >= 'A' && *b <= 'Z') ? static_cast<char>(*b + ('a' - 'A')) : *b;
                if (ca != cb)
                    return false;
            }
            return *a == '\0' && *b == '\0';
        };
        if (ieq(env, "1") || ieq(env, "on") || ieq(env, "true") || ieq(env, "yes"))
            mode = 1;
        // else invalid → keep mode=0 (typo-safe fallback)
    }
    g_require_stable_id_for_aot.store(mode != 0 ? 1 : 0, std::memory_order_relaxed);
}
// Issue #2238: counter reader — exposed via query:closure-stats
// `anonymous-aot-reject-total` key. Cumulative lifetime count.
extern "C" std::uint64_t aura_anonymous_aot_reject_total_v_read() noexcept {
    return g_anonymous_aot_reject_total.load(std::memory_order_relaxed);
}
// Issue #2238: test setter for require_stable_id_for_aot (mirrors
// aura_test_set_macro_expand_sandbox_strict pattern from #2235).
// Test-only API; production should use aura_set_require_stable_id_for_aot
// or aura_apply_require_stable_id_for_aot_env.
extern "C" void aura_test_set_require_stable_id_for_aot(int v) noexcept {
    g_require_stable_id_for_aot.store(v != 0 ? 1 : 0, std::memory_order_relaxed);
}
// Issue #2238: test counter reader — same value as
// aura_anonymous_aot_reject_total_v_read but under _test_ suffix
// for symmetry with aura_test_set_require_stable_id_for_aot.
extern "C" std::uint64_t aura_test_anonymous_aot_reject_total_v_read() noexcept {
    return g_anonymous_aot_reject_total.load(std::memory_order_relaxed);
}
// Issue #2238: reset counter to 0 for test-order isolation.
extern "C" void aura_test_reset_anonymous_aot_reject_total_for_test() noexcept {
    g_anonymous_aot_reject_total.store(0, std::memory_order_relaxed);
}
extern "C" void aura_counters_reset() {
    g_workspace_mtx_bypass_count.store(0, std::memory_order_relaxed);
    g_workspace_unchecked_fastpath_count.store(0, std::memory_order_relaxed);
    g_workspace_deopt_count.store(0, std::memory_order_relaxed);
    g_unchecked_pair_fallback_total.store(0, std::memory_order_relaxed);
    g_tls_pair_l2_defuse_stamp = UINT64_MAX;
    g_jit_macro_hygiene_consults.store(0, std::memory_order_relaxed);
    g_jit_macro_introduced_deopt.store(0, std::memory_order_relaxed);
    g_hygiene_ir_macro_marker_total.store(0, std::memory_order_relaxed);
    g_hygiene_ir_provenance_stamped_total.store(0, std::memory_order_relaxed);
    g_hygiene_ir_ancestor_propagation_total.store(0, std::memory_order_relaxed);   // #2764
    g_multi_eval_macro_marker_preserved_total.store(0, std::memory_order_relaxed); // #2764
    g_jit_macro_introduced_preserved_total.store(0, std::memory_order_relaxed);
    g_jit_macro_introduced_lost_total.store(0, std::memory_order_relaxed);
    g_jit_native_marker_preserved_total.store(0, std::memory_order_relaxed);
    g_jit_live_macro_fn_count.store(0, std::memory_order_relaxed);
    g_jit_macro_provenance_recoverable_total.store(0, std::memory_order_relaxed);
    for (unsigned i = 0; i < kJitMacroMarkerSlots; ++i) {
        g_jit_fn_source_marker[i].store(0, std::memory_order_relaxed);
        g_jit_fn_provenance[i].store(0, std::memory_order_relaxed);
    }
}
// ═══════════════════════════════════════════════════════════════════════════
// Issue #157 Phase 1: Lock hooks for the JIT runtime
// ═══════════════════════════════════════════════════════════════════════════
//
// Pattern: a function-pointer table set by CompilerService::register_jit_primitives
// (parallel to g_prim_dispatcher). The hooks let global C functions (aura_alloc_pair,
// aura_pair_car, etc.) participate in the Evaluator's workspace_mtx_ + defuse_version_
// protocol WITHOUT exposing the mutex as a global. service.ixx binds the hooks
// to Evaluator methods; if the hooks are unbound (no CompilerService), the bridge
// functions are no-ops (single-threaded default).
namespace {
struct LockHooks {
    void (*lock_read)(void*);            // shared_lock acquire
    void (*unlock_read)(void*);          // shared_lock release
    void (*lock_write)(void*);           // unique_lock acquire
    void (*unlock_write)(void*);         // unique_lock release
    std::uint64_t (*get_version)(void*); // current defuse_version_
    void (*yield_boundary)(void*);       // g_fiber_yield_mutation_boundary hook
    void* user_data;                     // typically the Evaluator*
};
static LockHooks g_lock_hooks = {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
static std::mutex s_lock_hooks_mtx;
} // namespace
extern "C" void aura_set_lock_hooks(void (*lock_read)(void*), void (*unlock_read)(void*),
                                    void (*lock_write)(void*), void (*unlock_write)(void*),
                                    std::uint64_t (*get_version)(void*),
                                    void (*yield_boundary)(void*), void* user_data) {
    // Issue #1312 (P0): synchronize setter with readers of g_lock_hooks.
    // Dedicated mutex: workspace write lock is implemented *via* these hooks
    // so we cannot call aura_lock_workspace_write here (not yet defined /
    // chicken-and-egg on first install).
    std::scoped_lock lock(s_lock_hooks_mtx);
    g_lock_hooks.lock_read = lock_read;
    g_lock_hooks.unlock_read = unlock_read;
    g_lock_hooks.lock_write = lock_write;
    g_lock_hooks.unlock_write = unlock_write;
    g_lock_hooks.get_version = get_version;
    g_lock_hooks.yield_boundary = yield_boundary;
    g_lock_hooks.user_data = user_data;
}
extern "C" void aura_clear_top_cell_getter_if_user(void* user);
extern "C" void aura_clear_keyword_hooks_if_user(void* user);
extern "C" void aura_clear_symbol_hooks_if_user(void* user); // Issue #4727
extern "C" void aura_clear_jit_error_display_if_user(void* user);
extern "C" void aura_clear_jit_vector_walk_if_user(void* user); // Issue #5176
extern "C" void aura_register_evaluator_runtime_hook_clearer(void (*fn)(void*));
static void clear_evaluator_runtime_hooks_impl(void* user) {
    if (!user)
        return;
    {
        std::scoped_lock lock(s_lock_hooks_mtx);
        if (g_lock_hooks.user_data == user)
            g_lock_hooks = {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
    }
    aura_clear_top_cell_getter_if_user(user);
    aura_clear_top_cell_setter_if_user(user);
    aura_clear_keyword_hooks_if_user(user);
    aura_clear_symbol_hooks_if_user(user); // Issue #4727
    aura_clear_jit_error_display_if_user(user);
    aura_clear_jit_vector_walk_if_user(user); // Issue #5176
}
namespace {
struct RegisterEvalHookClearer {
    RegisterEvalHookClearer() noexcept { // #4936
        aura_register_evaluator_runtime_hook_clearer(&clear_evaluator_runtime_hooks_impl);
    }
};
static RegisterEvalHookClearer g_register_eval_hook_clearer;
} // namespace
// Bridge wrappers — these are what runtime functions (aura_alloc_pair,
// aura_pair_car, etc.) call to participate in the locking protocol.
// They are NO-OPs when hooks are unbound (single-threaded default).
//
// Note: aura_workspace_locked_read/write (counter mirror of bypass_count)
// is also exposed for future jit:metrics "mutation protocol violations
// avoided" reporting (#157 AC). For Phase 1 we don't increment it on the
// lock-acquire path; that's deferred to Phase 1b when the JIT lowering
// starts emitting explicit lock acquire/release calls.
extern "C" void aura_lock_workspace_read() {
    if (g_lock_hooks.lock_read)
        g_lock_hooks.lock_read(g_lock_hooks.user_data);
}
extern "C" void aura_unlock_workspace_read() {
    if (g_lock_hooks.unlock_read)
        g_lock_hooks.unlock_read(g_lock_hooks.user_data);
}
extern "C" void aura_lock_workspace_write() {
    if (g_lock_hooks.lock_write)
        g_lock_hooks.lock_write(g_lock_hooks.user_data);
}
extern "C" void aura_unlock_workspace_write() {
    if (g_lock_hooks.unlock_write)
        g_lock_hooks.unlock_write(g_lock_hooks.user_data);
}
extern "C" std::uint64_t aura_get_defuse_version() {
    if (g_lock_hooks.get_version)
        return g_lock_hooks.get_version(g_lock_hooks.user_data);
    return 0;
}
// Issue #4600 §5: stable slot holding the address of the Evaluator's
// defuse_version_ atomic (published by the host when lock hooks are
// installed; CompilerService::install_lock_and_topcell_hooks_for_eval).
// The slot itself never moves, so car/cdr guards lower to two direct
// acquire loads (slot -> word) instead of one get_version hook call per
// access. Unset (hookless unit tests) the fallback word reads 0 forever,
// matching aura_get_defuse_version's hookless answer so the 0==0 fast
// path is preserved.
static std::atomic<std::uint64_t> g_jit_defuse_word_fallback{0};
static std::atomic<const std::atomic<std::uint64_t>*> g_jit_defuse_word{
    &g_jit_defuse_word_fallback};
extern "C" void aura_jit_set_defuse_word(const std::atomic<std::uint64_t>* w) {
    g_jit_defuse_word.store(w ? w : &g_jit_defuse_word_fallback, std::memory_order_release);
}
// Compile-time helper for the JIT lowering: the slot's stable address,
// baked into car/cdr guards as a constant (same pattern as the #4571
// pair segment directory base).
extern "C" std::uintptr_t aura_jit_defuse_word_slot_addr(void) {
    return aura::compiler::bits_from_ptr(&g_jit_defuse_word);
}
// Issue #4600 §4: cold-path note from a JIT car/cdr guard slow path (the
// defuse compare missed). Counts toward the per-fn deopt-storm policy.
extern "C" void aura_jit_note_guard_deopt(const char* name) {
    auto& s = aura::compiler::jit_assume::stats();
    s.guard_deopt_notes.fetch_add(1, std::memory_order_relaxed);
    if (name && name[0])
        aura::compiler::jit_assume::DeoptStorms::instance().note(name);
}
extern "C" void aura_yield_mutation_boundary() {
    if (g_lock_hooks.yield_boundary)
        g_lock_hooks.yield_boundary(g_lock_hooks.user_data);
}
// ── Forward declarations ──
// Shared pair / hash / arena-flag storage: runtime_ssot.cpp (libaura_tl_arena.so).
// Declarations in runtime_shared.h. Do not re-define here — dual defs break
// x86_64 load-time resolve for libaura_test_objects.so (CI issues suite).
// ── FlatHashTable open addressing (Issue #136) ──
//
// Slot metadata encoding:
//   0xFF = empty  (never occupied; probe stops here)
//   0x80 = occupied
//   0x7F = tombstone  (was occupied, now removed; probe continues)
//
// The lookup/insert/remove functions use a per-key splitmix64 hash
// and linear probing. The previous implementation used a linear
// scan over the entire table, which is O(capacity) per operation.
// The new implementation is O(1) average case, O(capacity) worst
// case (only when the table is near-full). Capacity is rarely
// exceeded in practice because tables are sized to the expected
// number of entries.
//
// Issue #4319: OpHashRef calls aura_hash_splitmix64 / aura_hash_probe_slot
// (these helpers). Empty stops. Tombstone continues. aura_hash_key_eq runs
// only on HASH_OCCUPIED, and the workspace read lock is not held across it.
// Issue #908: alias canonical empty-slot sentinel.
static constexpr uint8_t HASH_EMPTY = aura::compiler::hash::kEmptySlot;
static constexpr uint8_t HASH_OCCUPIED = 0x80;
// Issue #4612: the shared tombstone marker (hash_meta.h kTombstoneSlot) --
// the tree-walker's hash-remove! writes the same byte, so a slot the
// interpreter deleted stays a tombstone for the JIT probe too (the JIT
// probe keeps walking past it instead of ending the chain there).
static constexpr uint8_t HASH_TOMBSTONE = aura::compiler::hash::kTombstoneSlot;
// Splitmix64 hash for int64_t keys. Fast, well-distributed,
// stable across compile/runtime boundaries.
static inline uint64_t splitmix64_hash(int64_t key) {
    uint64_t x = static_cast<uint64_t>(key);
    x ^= x >> ::aura::scale::kThirtyThree;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> ::aura::scale::kThirtyThree;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> ::aura::scale::kThirtyThree;
    return x;
}
// Linear probe: (h + i) % cap. Returns the slot index for
// the i-th probe of hash h.
static inline uint64_t probe_slot(uint64_t h, uint64_t i, uint64_t cap) {
    return (h + i) % cap;
}
// Issue #4319: OpHashRef calls the same hash and probe as hash-set.
extern "C" std::uint64_t aura_hash_splitmix64(std::int64_t key) {
    return splitmix64_hash(key);
}
extern "C" std::uint64_t aura_hash_probe_slot(std::uint64_t h, std::uint64_t i, std::uint64_t cap) {
    if (cap == 0)
        return 0;
    return probe_slot(h, i, cap);
}
// Issue #4693: OpHashRef passes the operand bits. Match is_hash — Ref low
// tag and RefHash, not RefImmHash — before the pool shift. Fixnum 0 is
// table 0 if the shift runs first. The bit test is not a tenant load.
static bool hash_ref_operand_is_hash(int64_t hash_val) noexcept {
    const auto bits = static_cast<uint64_t>(hash_val);
    using aura::compiler::types::kRefLowTag;
    using aura::compiler::types::kRefTypeMask;
    using aura::compiler::types::kRefTypeShift;
    using aura::compiler::types::RefHash;
    if ((bits & 3ULL) != kRefLowTag)
        return false;
    return ((bits & kRefTypeMask) >> kRefTypeShift) == RefHash;
}
// Issue #4693: body of aura_hash_get_flat_table. The one-arg ABI (the IR
// call) forwards the owner hooks. Light-link tests pass caller and face
// here because those hooks are the weak stubs (#4036) — same gate, not a
// second model. A non-hash returns null before the shift, the lock, and
// any stamp load. An armed foreign or unstamped table returns null so the
// IR null path stores void 11 and never copies. Out of range misses with
// no deny, matching the tree prim. Soft/Off returns inside
// aura_hash_gate_checked before g_hash_tenants is read. A clean hit is
// one workspace read lock and one pointer fetch.
extern "C" const FlatHashTable*
aura_hash_get_flat_table_checked(int64_t hash_val, std::uint64_t caller_tenant, int sandbox_mode) {
    if (!hash_ref_operand_is_hash(hash_val))
        return nullptr;
    // Issue #157 Phase 2 / #6331: workspace read -> registry -> shard(hidx).
    aura_lock_workspace_read();
    const FlatHashTable* ht = nullptr;
    {
        const auto hidx = static_cast<std::size_t>(static_cast<uint64_t>(hash_val) >> 6u);
        const std::scoped_lock lock(aura_hash_registry_mutex(), aura_hash_shard_mutex(hidx));
        if (hidx < g_hash_tables.size() && g_hash_tables[hidx] != nullptr) {
            if (!aura_hash_gate_checked(hidx, caller_tenant, sandbox_mode, "hash-ref"))
                ht = g_hash_tables[hidx];
        }
    }
    aura_unlock_workspace_read();
    return ht;
}
extern "C" const FlatHashTable* aura_hash_get_flat_table(int64_t hash_val) {
    return aura_hash_get_flat_table_checked(hash_val, aura_jit_owner_capability_tenant(),
                                            aura_jit_owner_sandbox_mode());
}
// Issue #6331: acquire registry -> shard(hidx), validate/fetch g_hash_tables[hidx],
// release registry, and return with aura_hash_shard_mutex(hidx) held iff non-null.
extern "C" const FlatHashTable* aura_hash_get_flat_table_locked(int64_t hash_val) {
    if (!hash_ref_operand_is_hash(hash_val))
        return nullptr;
    const auto hidx = static_cast<std::size_t>(static_cast<uint64_t>(hash_val) >> 6u);
    const std::scoped_lock registry_lock(aura_hash_registry_mutex());
    aura_hash_shard_mutex(hidx).lock();
    if (hidx < g_hash_tables.size() && g_hash_tables[hidx] != nullptr) {
        if (!aura_hash_gate_checked(hidx, aura_jit_owner_capability_tenant(),
                                    aura_jit_owner_sandbox_mode(), "hash-ref")) {
            return g_hash_tables[hidx];
        }
    }
    aura_hash_shard_mutex(hidx).unlock();
    return nullptr;
}
extern "C" void aura_hash_shard_lock(int64_t hash_val) noexcept {
    const auto hidx = static_cast<std::size_t>(static_cast<uint64_t>(hash_val) >> 6u);
    aura_hash_shard_mutex(hidx).lock();
}
extern "C" void aura_hash_shard_unlock(int64_t hash_val) noexcept {
    const auto hidx = static_cast<std::size_t>(static_cast<uint64_t>(hash_val) >> 6u);
    aura_hash_shard_mutex(hidx).unlock();
}
// ── FlatHashTable allocation ──
// create / destroy live in runtime_ssot.cpp (libaura_tl_arena.so) so
// libaura_test_objects.so resolves them when the JIT SOs are mold
// --as-needed stripped (CI issues suite rc=127).
FlatHashTable* FlatHashTable::rebuild(uint64_t new_cap) const {
    const auto old_cap = capacity;
    const auto* old_meta = metadata();
    const auto* old_keys = keys();
    const auto* old_vals = values();
    auto* new_ht = create(new_cap);
    if (!new_ht)
        return nullptr;
    auto new_meta = new_ht->metadata();
    auto new_keys = new_ht->keys();
    auto new_vals = new_ht->values();
    // Issue #136: use probing on the new table. This places
    // entries in their correct hash-determined slot (or
    // following probe chain) instead of scanning linearly.
    for (uint64_t i = 0; i < old_cap; ++i) {
        if (old_meta[i] != HASH_OCCUPIED)
            continue; // skip empty + tombstones
        int64_t k = old_keys[i];
        int64_t v = old_vals[i];
        uint64_t h = splitmix64_hash(k);
        for (uint64_t j = 0; j < new_cap; ++j) {
            uint64_t slot = probe_slot(h, j, new_cap);
            if (new_meta[slot] == HASH_EMPTY) {
                new_meta[slot] = HASH_OCCUPIED;
                new_keys[slot] = k;
                new_vals[slot] = v;
                ++new_ht->size;
                break;
            }
        }
    }
    // Issue #4571: return the new block. The old code copied the grown
    // header and arrays back into `this` — a block sized for old_cap.
    return new_ht;
}
// ── Runtime state (shared between all JIT functions) ──────────
// Issue #4046: defined in the evaluator / arena TUs (not this extern "C" block).
extern "C" void* aura_current_eval_identity(void) noexcept;
extern "C" int aura_any_live_arena_resolves_object(void* p) noexcept;
// Issue #4124: bind contract for the #3973 env-cell notes — inventory mutex
// + last_object_remap_ resolve across every live arena + note of the BOUND
// address. Returns the bound ptr, or nullptr when not noted (Soft / Off).
extern "C" void* aura_bind_temporary_moving_live_ptr_any_arena(void* p) noexcept;
extern "C" {
// === Closure runtime ===
static std::vector<int64_t> g_closure_func_ids;          // func_id for each closure
static std::vector<std::vector<int64_t>> g_closure_envs; // env for each closure (heap)
// Parallel to g_closure_envs, indexed by cid (Issue #1309):
// 1 = allocated via aura_alloc_closure_arena (use freeable env storage),
// 0 = heap-only (aura_alloc_closure) — never take arena path.
static std::vector<std::uint8_t> g_closure_is_arena;
static std::vector<int64_t*> g_arena_closure_envs; // env ptrs for is_arena==1 cids
// Issue #1302: allocated slot count per arena env (bounds for OOB-safe reads).
static std::vector<size_t> g_arena_closure_env_sizes;
// Issue #660 Option 1: closure name for cross-module identity. Set via
// aura_closure_set_name() after aura_alloc_closure_arena(). Used as a
// fallback in aura_closure_call when the func_id lookup fails.
static std::vector<std::string> g_closure_names;
// Issue #1508: dual-provenance stamps for aura_closure_call freshness.
// bridge_epoch  ↔ aura_aot_func_table_epoch() (hot-swap / invalidate)
// defuse_version ↔ aura_get_aot_defuse_version() (mutate / EnvFrame proxy)
static std::vector<std::uint64_t> g_closure_bridge_epochs;
static std::vector<std::uint64_t> g_closure_defuse_versions;
// Issue #3471: independent table-generation stamp. Remount restamp of
// g_closure_bridge_epochs to the C-bridge clock must not wash a table
// miss. Stamped at alloc and on remap retarget; not on C-bridge remount.
static std::vector<std::uint64_t> g_closure_table_epochs;
// Issue #2092 / #2550: per-closure stable_func_id stamp (parallel to func_ids).
// Named set_name stamps via aura_get_or_preserve_stable_func_id() so the
// remap after reemit matches by stable id (not display name) — the
// display name is unstable under redefine / gensym / multi-define. 0
// means legacy / never stamped; remap falls back to name match (off by
// default, gated by aura_set_remap_name_fallback_enabled).
static std::vector<std::uint32_t> g_closure_stable_func_ids;
// Issue #4337: per-closure mangle epoch recorded at every named sid
// stamp (set_name / remap restamp / name-fallback remount). The remap
// generation check compares this against the CURRENT name binding's
// epoch — a recycled sid under the same display name from another eval
// carries a different epoch and must not remap onto the new native.
static std::vector<std::uint64_t> g_closure_binding_epoch;
// Issue #4339: per-closure recycle-generation serial recorded at the same
// named sid stamps as g_closure_binding_epoch. The bridge bumps a per-sid
// serial on every re-preservation from the retired pool; the remap check
// compares this against the CURRENT binding's serial so a recycled sid
// cannot wash the generation check under the owner-scoped frozen table
// (equal nonzero epochs). Unlike the epoch check, 0 is a meaningful value
// (fresh-sid binding) — plain equality, no legacy skip.
static std::vector<std::uint64_t> g_closure_binding_recycle_serial;
// Issue #2128: MustDeoptBeforeNextCall — set when reemit matched a live
// closure but remap could not retarget native. Cleared on remount success,
// remap, alloc reuse, or aura_closure_call force-deopt (exclusive + #2472).
// Issue #3247: the C ABI getter is sticky observe — Agent must not treat
// aura_get_closure_must_deopt_before_next_call as consume.
// Parallel to func_ids (0 = clear, 1 = must deopt before next native call).
static std::vector<std::uint8_t> g_closure_must_deopt;
// Issue #4417: remount-fail MustDeopt is not the #2128 one-shot belt.
// aura_closure_call leaves the flag set until a remount returns success.
// Cleared on that success, on heal / reuse / free, and by the explicit
// setter (one-shot). Not a closure table and not a query key.
static std::vector<std::uint8_t> g_closure_remount_fail_sticky;
static void closure_remount_fail_sticky_note_unlocked(std::size_t cid) noexcept {
    if (g_closure_remount_fail_sticky.size() <= cid) {
        const auto n = g_closure_func_ids.size();
        g_closure_remount_fail_sticky.resize(n > cid + 1 ? n : cid + 1, 0);
    }
    g_closure_remount_fail_sticky[cid] = 1;
}
static void closure_remount_fail_sticky_clear_unlocked(std::size_t cid) noexcept {
    if (cid < g_closure_remount_fail_sticky.size())
        g_closure_remount_fail_sticky[cid] = 0;
}
static bool closure_remount_fail_sticky_unlocked(std::size_t cid) noexcept {
    return cid < g_closure_remount_fail_sticky.size() && g_closure_remount_fail_sticky[cid] != 0;
}
// Issue #4418: a define installed a ScalarFn at a jit slot a live closure
// still dispatches, and that closure's name is not the define. Residual
// remount success and the #2128 one-shot consume must not clear MustDeopt
// until remap stores this closure's own jit id. Not the #4417 remount-fail
// belt (that one clears on success) and not a query key.
static std::vector<std::uint8_t> g_closure_slot_foreign;
static void closure_slot_foreign_note_unlocked(std::size_t cid) noexcept {
    if (g_closure_slot_foreign.size() <= cid) {
        const auto n = g_closure_func_ids.size();
        g_closure_slot_foreign.resize(n > cid + 1 ? n : cid + 1, 0);
    }
    g_closure_slot_foreign[cid] = 1;
}
static void closure_slot_foreign_clear_unlocked(std::size_t cid) noexcept {
    if (cid < g_closure_slot_foreign.size())
        g_closure_slot_foreign[cid] = 0;
}
static bool closure_slot_foreign_unlocked(std::size_t cid) noexcept {
    return cid < g_closure_slot_foreign.size() && g_closure_slot_foreign[cid] != 0;
}
// Issue #3323 (CI follow-up): sticky pure-anon overflow fence. The overflow
// stamps MustDeopt + bridge_epoch=0, but in processes with inactive epoch
// clocks bridge=0 equals the closure's unstamped birth state, and the first
// concurrent call consumes MustDeopt (#2128 force-deopt) — after which
// nothing fenced native dispatch. Set by the overflow helper; cleared only
// by remount heal observing dual-fresh green, or slot free/reuse. Parallel
// to func_ids (0 = clear, 1 = overflow fail-closed armed). Soft never arms.
static std::vector<std::uint8_t> g_closure_pure_anon_overflow_armed;
// Issue #2129: per-closure linear_ownership aggregate (0=Untracked).
// Stamped at alloc from host fingerprint; dual-checked on call.
static std::vector<std::uint8_t> g_closure_linear_state;
// Issue #2272: per-closure env_generation stamp (real env-frame
// generation axis per #2251, NOT the defuse proxy). Stamped at alloc
// from host env mirror + restamped on reemit restamp. aura_remount_
// closure_captures consults this as PRIMARY (defuse remains secondary).
static std::vector<std::uint64_t> g_closure_env_gen;
// Issue #2547: explicit workspace COW generation at capture time.
// True multi-COW axis (not bridge_epoch proxy). Soft-migrate within
// same cow_gen; cross-gen dual-miss → hard CowGenMismatch (#2240).
// Still does NOT open cross-workspace hot-update write (#2178/#2275).
static std::vector<std::uint64_t> g_closure_cow_gens;
// Issue #2092 / #2369: process-global toggle for the LEGACY name-fallback
// rewrite path in aura_remap_live_closures_after_reemit. Off by default
// (production sole primary = stable_func_id). Enable only for migration
// tests via aura_set_remap_name_fallback_enabled(1). Production security
// defaults force off (apply_production_security_defaults / #2369).
// Atomic for lock-free reads from the remap hot path.
static std::atomic<bool> g_remap_name_fallback_enabled{false};
extern "C" void aura_set_remap_name_fallback_enabled(int v) {
    g_remap_name_fallback_enabled.store(v != 0, std::memory_order_release);
}
extern "C" int aura_get_remap_name_fallback_enabled(void) {
    return g_remap_name_fallback_enabled.load(std::memory_order_acquire) ? 1 : 0;
}
// Issue #1361: free bitmap + free-list for per-closure free + ID reuse.
// g_closure_freed[i]==1 means slot i is free (must not call/capture).
static std::vector<std::uint8_t> g_closure_freed;
static std::vector<size_t> g_closure_free_list;
// Issue #4036: owning principal per closure slot — capability_tenant_id_ of
// the owner Evaluator at alloc (the same principal require_effect records);
// 0 = legacy unstamped. Parallel to g_closure_func_ids. No new Effect bit,
// no query key, no second capability model.
static std::vector<std::uint64_t> g_closure_tenants;
static std::atomic<std::uint64_t> g_closure_free_total{0};
static std::atomic<std::uint64_t> g_closure_reuse_total{0};
// Always-on table lock: workspace write hooks are NO-OPs until
// aura_set_lock_hooks installs them (stdin / unit tests). Without
// this mutex, concurrent free/alloc races (double-free).
static std::shared_mutex g_closure_table_mtx;
// Issue #5991: callers that already hold the Workspace rank (e.g. a
// MutationBoundaryGuard exit driving reemit) must never block on the
// Closures rank: JIT runtime paths acquire g_closure_table_mtx then
// workspace, so waiting here would invert Workspace -> Closures and
// ABBA-deadlock. Reemit/remount helpers are opportunistic; under a
// Workspace hold try_lock and skip this pass on contention.
static bool lock_closure_table_under_workspace(std::unique_lock<std::shared_mutex>& out) noexcept {
    out = std::unique_lock<std::shared_mutex>(g_closure_table_mtx, std::defer_lock);
    if (aura::compiler::lock_order::is_held(aura::compiler::lock_order::Level::Workspace)) {
        return out.try_lock();
    }
    out.lock();
    return true;
}
// Issue #2128: host/test hooks for MustDeoptBeforeNextCall (after mtx).
extern "C" void aura_closure_set_must_deopt(std::int64_t closure_id, int v) {
    if (closure_id < 0)
        return;
    std::unique_lock<std::shared_mutex> lock(g_closure_table_mtx);
    const auto cid = static_cast<std::size_t>(closure_id);
    if (cid >= g_closure_func_ids.size())
        return;
    if (g_closure_must_deopt.size() <= cid)
        g_closure_must_deopt.resize(g_closure_func_ids.size(), 0);
    g_closure_must_deopt[cid] = v != 0 ? 1 : 0;
    // Explicit setter is the one-shot belt. Remount-fail sticky is not.
    // Issue #4418: foreign-slot stays even when this zeros MustDeopt.
    closure_remount_fail_sticky_clear_unlocked(cid);
}
// Issue #2501 / #3540: post-bump epoch invariant — walk JIT live-closure
// table and force MustDeopt on gen-behind OR sid-stale survivors (not
// already MustDeopt, not freed). Dual-fresh AND: native-fresh iff
// bridge_epoch matches the table epoch AND the stamped sid still matches
// the live name→sid map for that identity. sid==0 (legacy / anonymous)
// skips like be==0. live==0 skips (no current mapping). Reuses
// aura_lookup_stable_func_id; does not invent a process-wide current sid
// (that would mark every closure whose sid is not the newest assigned
// id). One extra sid load + one compare. Returns newly-marked count.
// C ABI aura_epoch_invariant_must_deopt_stale_live_closures lives in
// runtime_ssot.cpp and forwards here (same walk body). External C linkage
// ensures ELF dynamic interposition resolves the registered callback to the
// same DSO that provides aura_alloc_closure and owns its static closure tables
// even when inline g_epoch_must_deopt_reg runs once from a sibling DSO.
extern "C" std::size_t aura_epoch_invariant_must_deopt_stale_live_closures_impl(void) {
    const auto cur = aura_aot_func_table_epoch();
    std::unique_lock<std::shared_mutex> lock(g_closure_table_mtx);
    const auto n = g_closure_func_ids.size();
    if (g_closure_must_deopt.size() < n)
        g_closure_must_deopt.resize(n, 0);
    if (g_closure_bridge_epochs.size() < n)
        g_closure_bridge_epochs.resize(n, 0);
    if (g_closure_stable_func_ids.size() < n)
        g_closure_stable_func_ids.resize(n, 0);
    if (g_closure_names.size() < n)
        g_closure_names.resize(n);
    if (g_closure_freed.size() < n)
        g_closure_freed.resize(n, 0);
    std::size_t marked = 0;
    std::uint64_t sid_stale_marked = 0;
    for (std::size_t cid = 0; cid < n; ++cid) {
        if (g_closure_freed[cid] != 0)
            continue; // free slot
        if (g_closure_must_deopt[cid] != 0)
            continue; // already MustDeopt
        const auto be = g_closure_bridge_epochs[cid];
        const bool epoch_ok = (be == 0 || be == cur);
        // Extra read + compare vs live name→sid (existing map, MVP
        // single-workspace lookup). Soft/Off: this walk is not invoked
        // from run_epoch_invariant_if_enabled when mode==0.
        bool sid_stale = false;
        const auto sid = g_closure_stable_func_ids[cid];
        if (sid != 0 && !g_closure_names[cid].empty()) {
            const auto live = aura_lookup_stable_func_id(g_closure_names[cid].c_str());
            if (live != 0 && live != sid)
                sid_stale = true;
        }
        if (epoch_ok && !sid_stale)
            continue;
        g_closure_must_deopt[cid] = 1;
        ++marked;
        if (sid_stale)
            ++sid_stale_marked;
    }
    if (sid_stale_marked > 0)
        aura_epoch_invariant_note_sid_stale(sid_stale_marked);
    return marked;
}
extern "C" void aura_register_epoch_must_deopt_fn(std::size_t (*fn)(void));
struct JitEpochMustDeoptReg {
    JitEpochMustDeoptReg() noexcept { // #4936
        aura_register_epoch_must_deopt_fn(
            &aura_epoch_invariant_must_deopt_stale_live_closures_impl);
    }
};
[[maybe_unused]] inline JitEpochMustDeoptReg g_epoch_must_deopt_reg;
static std::uint64_t jit_closure_bridge_stamp_now() noexcept;
// Issue #2501 test: force a live JIT closure's bridge_epoch one behind.
extern "C" void aura_inject_stale_closure_bridge_epoch_for_test(std::int64_t closure_id) {
    if (closure_id < 0)
        return;
    std::unique_lock<std::shared_mutex> lock(g_closure_table_mtx);
    const auto cid = static_cast<std::size_t>(closure_id);
    if (cid >= g_closure_func_ids.size())
        return;
    if (cid < g_closure_freed.size() && g_closure_freed[cid] != 0)
        return;
    if (g_closure_bridge_epochs.size() <= cid)
        g_closure_bridge_epochs.resize(cid + 1, 0);
    const auto cur = jit_closure_bridge_stamp_now();
    g_closure_bridge_epochs[cid] = cur > 0 ? cur - 1 : 0;
    // Ensure not already MustDeopt so the walk can mark it.
    if (g_closure_must_deopt.size() <= cid)
        g_closure_must_deopt.resize(cid + 1, 0);
    g_closure_must_deopt[cid] = 0;
    closure_remount_fail_sticky_clear_unlocked(cid);
    closure_slot_foreign_clear_unlocked(cid);
}
extern "C" int aura_closure_get_must_deopt(std::int64_t closure_id) {
    if (closure_id < 0)
        return 0;
    std::shared_lock<std::shared_mutex> lock(g_closure_table_mtx);
    const auto cid = static_cast<std::size_t>(closure_id);
    if (cid >= g_closure_must_deopt.size())
        return 0;
    return g_closure_must_deopt[cid] != 0 ? 1 : 0;
}
// Issue #2238 / #3247: before-next-call observe gate. Returns current
// MustDeoptBeforeNextCall flag; does **not** clear. Agent / tests must
// not treat this as consume. Clear happens on remount success, remap,
// alloc, or aura_closure_call force-deopt (exclusive + #2472 identity).
extern "C" int aura_get_closure_must_deopt_before_next_call(std::int64_t closure_id) {
    if (closure_id < 0)
        return 0;
    std::shared_lock<std::shared_mutex> lock(g_closure_table_mtx);
    const auto cid = static_cast<std::size_t>(closure_id);
    if (cid >= g_closure_must_deopt.size())
        return 0;
    return g_closure_must_deopt[cid] != 0 ? 1 : 0;
}
// Issue #1485 C2: per-closure provenance accessors (extern "C") for
// JIT emit-side freshness probe infrastructure. Reads under shared lock
// so concurrent alloc/free (which resize these vectors under
// g_closure_table_mtx unique_lock) don't race.
//
// Issue #1706: out-of-range returns 0 for bridge_epoch / defuse_version
// (legacy #1485 convention, same as aura_closure_call inline read).
// 0 is ALSO a valid epoch for a newly allocated live slot — callers
// MUST disambiguate with aura_closure_exists(id) first (Option B).
// Declared AFTER g_closure_table_mtx (file-scope static must precede use).
extern "C" int aura_closure_exists(std::int64_t closure_id) {
    closure_id = decode_jit_closure_id(closure_id);
    if (closure_id < 0)
        return 0;
    std::shared_lock<std::shared_mutex> lock(g_closure_table_mtx);
    const auto cid = static_cast<std::size_t>(closure_id);
    // Slot was allocated at least once (may still be freed — pair with
    // aura_closure_is_freed for live-call gating).
    return cid < g_closure_func_ids.size() ? 1 : 0;
}
extern "C" std::uint64_t aura_get_closure_bridge_epoch(std::int64_t closure_id) {
    if (closure_id < 0)
        return 0;
    std::shared_lock<std::shared_mutex> lock(g_closure_table_mtx);
    const auto cid = static_cast<std::size_t>(closure_id);
    if (cid >= g_closure_bridge_epochs.size())
        return 0;
    // Issue #1656: a freed slot must not return its stale provenance value.
    // g_closure_freed[cid]==1 means the slot was freed via aura_free_closure;
    // emit-side LLVM IR probes this value as a freshness check, so a stale
    // hit would cause false-fresh calls into freed memory (UB). Return 0
    // so the caller can compare `get() != aura_get_current_bridge_epoch()`
    // and correctly observe stale. Complements #1706's aura_closure_exists
    // contract: callers wanting OOR-vs-valid disambiguation should call
    // aura_closure_exists first; this accessor now also returns 0 for
    // freed slots, so 0 == either OOR *or* freed *or* valid-0.
    if (cid < g_closure_freed.size() && g_closure_freed[cid] != 0)
        return 0;
    return g_closure_bridge_epochs[cid];
}
extern "C" std::uint64_t aura_get_closure_defuse_version(std::int64_t closure_id) {
    if (closure_id < 0)
        return 0;
    std::shared_lock<std::shared_mutex> lock(g_closure_table_mtx);
    const auto cid = static_cast<std::size_t>(closure_id);
    if (cid >= g_closure_defuse_versions.size())
        return 0;
    // Issue #1656: same freed-bitmap guard as aura_get_closure_bridge_epoch
    // (see comment there for the emit-side LLVM IR freshness-probe rationale).
    if (cid < g_closure_freed.size() && g_closure_freed[cid] != 0)
        return 0;
    return g_closure_defuse_versions[cid];
}
// ── Closure inline cache (monomorphic, direct-mapped) ──
// Caches the resolved function pointer + metadata for recently-accessed closures.
// This eliminates vector lookup overhead on repeated calls to the same closure.
//
// Issue #1707: seqlock-style generation on each entry. Plain struct
// assignment was not atomic; invalidate under shared table lock (stale
// deopt path) could tear with concurrent fast-path readers. Odd generation
// means write in progress; even + matching g1/g2 means a consistent snapshot.
namespace {

    constexpr int CLOSURE_CACHE_SIZE = 64;
    struct ClosureCacheEntry {
        std::atomic<std::uint64_t> generation{0}; // even = stable, odd = write
        std::atomic<int64_t> closure_id{-1};
        std::atomic<int64_t (*)(int64_t*, uint32_t)> fn{nullptr};
        std::atomic<int32_t> local_count{0};
        std::atomic<int32_t> arg_count{0};
        std::atomic<int32_t> env_count{0};
    };
    ClosureCacheEntry g_closure_cache[CLOSURE_CACHE_SIZE];
    std::atomic<std::uint64_t> g_closure_cache_generation_mismatch_total{0};
    // Issue #6344: invalidation runs under the shared table lock, so two
    // writers can target one entry concurrently. Claim the odd write phase
    // with a CAS (one writer owns odd at a time); the release fence keeps
    // payload stores after the odd marker on weak memory.
    std::uint64_t closure_cache_write_begin(ClosureCacheEntry& entry) noexcept {
        auto generation = entry.generation.load(std::memory_order_acquire);
        for (;;) {
            if ((generation & 1ull) != 0) {
                generation = entry.generation.load(std::memory_order_acquire);
                continue;
            }
            if (entry.generation.compare_exchange_weak(generation, generation + 1,
                                                       std::memory_order_acq_rel,
                                                       std::memory_order_acquire))
                break;
        }
        aura::util::thread_fence(std::memory_order_release);
        return generation;
    }
    void closure_cache_write_end(ClosureCacheEntry& entry, std::uint64_t generation) noexcept {
        entry.generation.store(generation + 2, std::memory_order_release);
    }
    void clear_closure_cache_entry(ClosureCacheEntry& entry) {
        const auto generation = closure_cache_write_begin(entry);
        entry.closure_id.store(-1, std::memory_order_relaxed);
        entry.fn.store(nullptr, std::memory_order_relaxed);
        entry.local_count.store(0, std::memory_order_relaxed);
        entry.arg_count.store(0, std::memory_order_relaxed);
        entry.env_count.store(0, std::memory_order_relaxed);
        closure_cache_write_end(entry, generation);
    }
    void write_closure_cache_entry(ClosureCacheEntry& entry, int64_t closure_id,
                                   int64_t (*func)(int64_t*, uint32_t), int32_t local_count,
                                   int32_t arg_count, int32_t env_count) {
        const auto generation = closure_cache_write_begin(entry);
        entry.closure_id.store(closure_id, std::memory_order_relaxed);
        entry.fn.store(func, std::memory_order_relaxed);
        entry.local_count.store(local_count, std::memory_order_relaxed);
        entry.arg_count.store(arg_count, std::memory_order_relaxed);
        entry.env_count.store(env_count, std::memory_order_relaxed);
        closure_cache_write_end(entry, generation);
    }
    void invalidate_closure_cache_for(int64_t closure_id) {
        const int cache_idx = static_cast<int>(closure_id % CLOSURE_CACHE_SIZE);
        // Intentionally unsynchronized relaxed pre-check for a "maybe invalidate" decision;
        // clear_closure_cache_entry() serializes the actual slot clear via the seqlock CAS.
        if (g_closure_cache[cache_idx].closure_id.load(std::memory_order_relaxed) == closure_id)
            clear_closure_cache_entry(g_closure_cache[cache_idx]);
        // Also scan in case of collisions that left other slots (rare; size=64)
        for (int i = 0; i < CLOSURE_CACHE_SIZE; ++i) {
            if (g_closure_cache[i].closure_id.load(std::memory_order_relaxed) == closure_id)
                clear_closure_cache_entry(g_closure_cache[i]);
        }
    }

} // namespace
// Issue #2017: public C entry for proactive invalidate after env compact remap.
extern "C" void aura_invalidate_closure_cache_for(std::int64_t closure_id) {
    if (closure_id < 0)
        return;
    invalidate_closure_cache_for(closure_id);
}
// Issue #2042: bulk clear after soft/hard invalidate so PrimCall hot path
// cannot apply through a cache entry whose live closure was just expired.
extern "C" void aura_invalidate_all_closure_caches(void) {
    for (int i = 0; i < CLOSURE_CACHE_SIZE; ++i)
        clear_closure_cache_entry(g_closure_cache[i]);
}
extern "C" std::uint64_t aura_closure_cache_generation_mismatch_total(void) {
    return g_closure_cache_generation_mismatch_total.load(std::memory_order_relaxed);
}
// Issue #3447: stamp the facade C-bridge clock when it is tracking so
// aura_is_jit_closure_fresh (C-bridge AND table) is green after
// remap-retarget (alloc / match_id path). Table-only tests leave
// C-bridge at 0 and keep stamping g_aot_table_epoch. No table force-bump.
// Issue #3503: capture remount (residual tick / covered named) must
// NOT restamp this clock — that washed dual-fresh while g_jit_fns.fn
// stayed pre-mutate.
static std::uint64_t jit_closure_bridge_stamp_now() noexcept {
    const auto c = aura_get_current_bridge_epoch();
    if (c != 0)
        return c;
    return aura_aot_func_table_epoch();
}
// Issue #3471: bind the closure to the live table generation. Alloc and
// remap-retarget only — C-bridge remount must not overwrite this stamp.
static void stamp_closure_table_epoch_locked(size_t cid) noexcept {
    const auto n = g_closure_func_ids.size();
    const auto need = n > cid + 1 ? n : cid + 1;
    if (g_closure_table_epochs.size() < need)
        g_closure_table_epochs.resize(need, 0);
    if (cid < g_closure_table_epochs.size())
        g_closure_table_epochs[cid] = aura_aot_func_table_epoch();
}
// Issue #4521: pre-drop ScalarFn posture. Defined with the ScalarFn
// registry below: fn_is_define_dropped_locked reports whether a pointer
// is one a define drop removed; the slot variant resolves the closure's
// live fn first. Readers hold the closure-table unique (quiet residual
// tick) or the workspace write lock (register publish).
static bool fn_is_define_dropped_locked(int64_t (*fn)(int64_t*, uint32_t)) noexcept;
static bool jit_slot_fn_is_define_dropped_unlocked(std::size_t cid) noexcept;
// Issue #3503: capture remount success restamps env_gen only. Clear
// MustDeopt iff dual-fresh already holds on the unstamped C-bridge /
// defuse / table (otherwise residual tick would wash leave-native).
// Issue #3746: dual-fresh skips the table domain when cap_table==0 and
// C-bridge tracking is on — do not clear MustDeopt while the live table
// is tracking and this closure has no table stamp (pre-reemit fn_ptr).
// Remap-retarget stamps table; then a later remount may clear. No table
// restamp here (#3503). Caller holds exclusive g_closure_table_mtx.
static void note_capture_remount_ok_keep_epochs_unlocked(std::size_t cid,
                                                         std::uint64_t live_env) noexcept {
    if (cid < g_closure_env_gen.size())
        g_closure_env_gen[cid] = live_env;
    const auto cap_bridge = cid < g_closure_bridge_epochs.size() ? g_closure_bridge_epochs[cid] : 0;
    const auto cap_defuse =
        cid < g_closure_defuse_versions.size() ? g_closure_defuse_versions[cid] : 0;
    const auto cap_table = cid < g_closure_table_epochs.size() ? g_closure_table_epochs[cid] : 0;
    // Keep MustDeopt when table tracking is live and this slot is unstamped.
    if (cap_table == 0 && aura_aot_func_table_epoch() != 0) {
        invalidate_closure_cache_for(static_cast<std::int64_t>(cid));
        return;
    }
    if (aura_is_jit_closure_fresh(cap_bridge, cap_defuse, cap_table)) {
        // Issue #4417: a fresh remount heals remount-fail. Issue #4418: a
        // foreign jit slot stays MustDeopt and keeps the overflow fence.
        closure_remount_fail_sticky_clear_unlocked(cid);
        // Issue #4521: an unnamed pre-drop reinstall publishes without a
        // #4418 note, so the slot is not foreign — but the installed
        // pointer is still a drop-removed (pre-mutate) ScalarFn. The
        // quiet residual tick must not heal MustDeopt while that pointer
        // sits in the slot; a post-store reemit installs a different fn
        // and heals normally.
        if (!closure_slot_foreign_unlocked(cid) && !jit_slot_fn_is_define_dropped_unlocked(cid)) {
            if (cid < g_closure_must_deopt.size())
                g_closure_must_deopt[cid] = 0;
            // Issue #3323: remount heal with dual-fresh green disarms the
            // sticky overflow fence (same heal as MustDeopt above).
            if (cid < g_closure_pure_anon_overflow_armed.size())
                g_closure_pure_anon_overflow_armed[cid] = 0;
        }
    }
    invalidate_closure_cache_for(static_cast<std::int64_t>(cid));
}
// Issue #1508: stamp dual provenance (table epoch + defuse) at alloc.
// Issue #2272: also stamp env_generation from the host mirror so the
// PRIMARY env axis in aura_remount_closure_captures catches compact /
// RegionExclusive writer drift.
// Issue #2547: stamp cow_gen_at_capture from live workspace COW generation.
static void stamp_closure_provenance_locked(size_t cid) {
    const std::uint64_t bridge = jit_closure_bridge_stamp_now();
    const std::uint64_t defuse = aura_get_aot_defuse_version();
    const std::uint64_t env_gen = aura_get_aot_live_env_frame_version();
    const std::uint64_t cow_gen = aura_get_live_workspace_cow_gen();
    const auto n = g_closure_func_ids.size();
    if (g_closure_bridge_epochs.size() < n)
        g_closure_bridge_epochs.resize(n, 0);
    if (g_closure_defuse_versions.size() < n)
        g_closure_defuse_versions.resize(n, 0);
    if (g_closure_env_gen.size() < n)
        g_closure_env_gen.resize(n, 0);
    if (g_closure_cow_gens.size() < n)
        g_closure_cow_gens.resize(n, 0);
    if (cid >= n)
        return;
    g_closure_bridge_epochs[cid] = bridge;
    g_closure_defuse_versions[cid] = defuse;
    g_closure_env_gen[cid] = env_gen;
    g_closure_cow_gens[cid] = cow_gen;
}
// Issue #2371 / #2505 / #2547: production-default-on soft migrate policy.
// AURA_CROSS_COW_SOFT_MIGRATE=0 disables; unset / 1 → on.
// Contract (call-time only; single-workspace MVP — see aura_jit_bridge.h):
//   Soft: live + linear-safe + |epoch_delta| ≤ K + same cow_gen (#2547)
//   Hard: freed / linear / far-behind / remount-fail / disabled / cow_gen
// Reason codes mirror aura_bump_cross_cow_hard_reject_reason.
// #2547: CowGenMismatch=7 (cross true workspace COW gen; not bridge proxy).
enum class CrossCowHardReject : std::uint8_t {
    None = 0,
    Disabled = 1,
    Freed = 2,
    FarBehind = 3,
    Linear = 4,
    RemountFail = 5,
    Other = 6,
    CowGenMismatch = 7, // #2547
};
static bool cross_cow_soft_migrate_enabled_() noexcept {
    if (const char* e = ::aura::config::raw(::aura::config::Key::AURA_CROSS_COW_SOFT_MIGRATE))
        return e[0] != '0' && e[0] != '\0';
    return true;
}
// Max generation lag K for soft migrate (0 = unlimited). Default 4096.
// Far-behind stamps hard-reject (COW clone long detached from live gen).
// Override: AURA_CROSS_COW_SOFT_MIGRATE_MAX_DRIFT=<N>.
static std::uint64_t cross_cow_soft_migrate_max_drift_() noexcept {
    if (const char* e =
            ::aura::config::raw(::aura::config::Key::AURA_CROSS_COW_SOFT_MIGRATE_MAX_DRIFT)) {
        char* end = nullptr;
        const auto v = std::strtoull(e, &end, 10);
        if (end != e)
            return static_cast<std::uint64_t>(v);
    }
    return ::aura::scale::kFourK;
}
extern "C" int aura_cross_cow_soft_migrate_enabled(void) noexcept {
    return cross_cow_soft_migrate_enabled_() ? 1 : 0;
}
extern "C" std::uint64_t aura_cross_cow_soft_migrate_max_drift(void) noexcept {
    return cross_cow_soft_migrate_max_drift_();
}
static bool cross_cow_drift_within_cap_(std::uint64_t captured, std::uint64_t current) noexcept {
    if (current == 0 || captured == 0)
        return true; // inactive domain or unstamped → restamp OK
    const auto max_d = cross_cow_soft_migrate_max_drift_();
    if (max_d == 0)
        return true;
    const auto lag = (current > captured) ? (current - captured) : (captured - current);
    return lag <= max_d;
}
static void cross_cow_note_hard_(CrossCowHardReject r) noexcept {
    aura_bump_cross_cow_hard_reject_reason(static_cast<std::uint8_t>(r));
    // Issue #2547 / #2240: stamp CrossWorkspaceReject on call path when
    // cow_gen mismatch (Agents poll last-cross-workspace-reject-reason).
    if (r == CrossCowHardReject::CowGenMismatch) {
        aura_test_set_last_cross_workspace_reject_reason(
            static_cast<std::uint8_t>(CrossWorkspaceReject::CowGenMismatch));
    }
}
// Issue #2547: cow_gen mismatch helper. live==0 → domain inactive (no hard).
// cap==0 && live!=0 → legacy unstamped; soft restamp will fill gen.
// Both non-zero and unequal → hard CowGenMismatch (AC2 default).
static bool closure_cow_gen_mismatch_(std::size_t cid) noexcept {
    const std::uint64_t live = aura_get_live_workspace_cow_gen();
    if (live == 0)
        return false; // domain inactive
    if (cid >= g_closure_cow_gens.size())
        return false; // unstamped / OOB → restamp path
    const std::uint64_t cap = g_closure_cow_gens[cid];
    if (cap == 0)
        return false; // legacy unstamped — soft restamp fills
    return cap != live;
}
// Forward decl: remount body (defined later in this TU).
static int aura_remount_closure_captures_unlocked(std::int64_t closure_id,
                                                  std::uint64_t live_env_gen,
                                                  std::uint8_t linear_fp);
// Issue #2503: remount + MustDeopt + batch_deopt shared fail path.
static int remount_or_force_deopt_unlocked(std::int64_t closure_id, std::uint64_t live_env_gen,
                                           std::uint8_t linear_fp,
                                           std::uint64_t batch_deopt_epoch) noexcept;
static int aura_closure_has_env_or_linear_captures_unlocked(std::int64_t closure_id);
// Issue #2371 / #2505: exclusive soft restamp of dual-epoch (+ remount).
// Caller must NOT hold g_closure_table_mtx or workspace read. Returns 1 on
// success (caller re-takes shared locks and continues native). On fail
// notes hard-reject reason (#2505) then returns 0 (caller hard-rejects).
static int try_cross_cow_soft_migrate_(std::size_t cid) noexcept {
    if (!cross_cow_soft_migrate_enabled_()) {
        cross_cow_note_hard_(CrossCowHardReject::Disabled);
        return 0;
    }
    std::unique_lock<std::shared_mutex> wlock(g_closure_table_mtx);
    aura_lock_workspace_write();
    if (cid >= g_closure_func_ids.size()) {
        cross_cow_note_hard_(CrossCowHardReject::Other);
        aura_unlock_workspace_write();
        return 0;
    }
    if (cid < g_closure_freed.size() && g_closure_freed[cid] != 0) {
        cross_cow_note_hard_(CrossCowHardReject::Freed);
        aura_unlock_workspace_write();
        return 0;
    }
    // Issue #2547: explicit COW-gen axis — cross-gen hard-rejects by default
    // (bridge_epoch soft is NOT a substitute for true COW migration).
    // Soft within same gen continues below; unstamped (0) restamps on success.
    if (closure_cow_gen_mismatch_(cid)) {
        cross_cow_note_hard_(CrossCowHardReject::CowGenMismatch);
        aura_unlock_workspace_write();
        return 0;
    }
    const std::uint64_t cap_bridge =
        cid < g_closure_bridge_epochs.size() ? g_closure_bridge_epochs[cid] : 0;
    const std::uint64_t cap_defuse =
        cid < g_closure_defuse_versions.size() ? g_closure_defuse_versions[cid] : 0;
    const std::uint64_t cur_bridge = aura_aot_func_table_epoch();
    const std::uint64_t cur_c_bridge = aura_get_current_bridge_epoch();
    const std::uint64_t cur_defuse = aura_get_aot_defuse_version();
    if (!cross_cow_drift_within_cap_(cap_bridge, cur_bridge) ||
        !cross_cow_drift_within_cap_(cap_defuse, cur_defuse)) {
        cross_cow_note_hard_(CrossCowHardReject::FarBehind);
        aura_unlock_workspace_write();
        return 0;
    }
    // Issue #3410: production probe — same-gen drift is mutate-driven.
    // In production, even within-cap drift (cap_defuse != cur_defuse or
    // cap_bridge != cur_bridge) means the cid was stamped before a mutate
    // advanced defuse_version / bridge_epoch. hard_invalidate_via_facade
    // (hot_update_registry.cpp:132) bumps bridge_epoch + defuse_version +
    // aot table epoch in sequence on every mark_define_dirty /
    // invalidate_function call. True COW catch-up goes through the
    // cow_gen_mismatch hard-reject (#2547) above. Soft/Off retains the
    // existing restamp path (zero extra when production probe == 0).
    // Reuses existing cross_cow_hard_reject_total + MustDeopt counters
    // (no new metric per AC5). Production Restrict/Strict + mutate-driven
    // dual-fresh must NOT soft-migrate onto pre-mutate g_jit_fns.fn —
    // MustDeopt forces reemit remap to retarget.
    // Issue #3447: owner-scoped hard invalidate freezes g_aot_table_epoch
    // so table cur_bridge can still match. Dual-fresh already misses on
    // g_current_bridge_epoch; this probe must see that miss too or
    // restamp-and-continue would wash leave-native on this call.
    // Issue #3851: production + bridge tracking treats cap_bridge==0 as
    // stale (budget-skip / overflow poison, or never-stamped). The both-
    // sides-nonzero #3410 shape let unstamped/poisoned bridge escape
    // soft-migrate and wash leave-native after MustDeopt consume.
    if (aura::compiler::typed_audit::production_defaults_active()) {
        const bool bridge_tracking = (cur_bridge != 0 || cur_c_bridge != 0);
        if ((bridge_tracking && cap_bridge == 0) ||
            (cap_defuse != 0 && cur_defuse != 0 && cap_defuse != cur_defuse) ||
            (cap_bridge != 0 && cur_bridge != 0 && cap_bridge != cur_bridge) ||
            (cap_bridge != 0 && cur_c_bridge != 0 && cap_bridge != cur_c_bridge)) {
            if (cid >= g_closure_must_deopt.size())
                g_closure_must_deopt.resize(g_closure_func_ids.size(), 0);
            g_closure_must_deopt[cid] = 1;
            cross_cow_note_hard_(CrossCowHardReject::Other);
            aura_unlock_workspace_write();
            return 0;
        }
    }
    const std::uint8_t lin = cid < g_closure_linear_state.size() ? g_closure_linear_state[cid] : 0;
    if (lin != 0) {
        // Issue #2505: linear fingerprint drift vs live → hard reject
        // (linear-moved / ownership epoch advanced past capture stamp).
        const auto live_lin_fp = aura_get_aot_live_linear_state_fingerprint();
        if (live_lin_fp != 0 && lin != live_lin_fp) {
            cross_cow_note_hard_(CrossCowHardReject::Linear);
            aura_unlock_workspace_write();
            return 0;
        }
        const char* cname = (cid < g_closure_names.size() && !g_closure_names[cid].empty())
                                ? g_closure_names[cid].c_str()
                                : nullptr;
        if (aura_jit_linear_epoch_safety_check(cname, lin, /*opcode=*/0) != 0) {
            cross_cow_note_hard_(CrossCowHardReject::Linear);
            aura_unlock_workspace_write();
            return 0;
        }
    }
    if (aura_closure_has_env_or_linear_captures_unlocked(static_cast<std::int64_t>(cid))) {
        const auto live_env = aura_get_aot_live_env_frame_version();
        const auto live_lin = aura_get_aot_live_linear_state_fingerprint();
        // Align env_gen stamp so remount PRIMARY axis can pass after COW.
        if (cid >= g_closure_env_gen.size())
            g_closure_env_gen.resize(g_closure_func_ids.size(), 0);
        g_closure_env_gen[cid] = live_env;
        // Issue #2503: shared fail path — remount fail sets MustDeopt +
        // batch_deopt so half-remount cannot leave native path live.
        if (remount_or_force_deopt_unlocked(static_cast<std::int64_t>(cid), live_env, live_lin,
                                            cur_bridge) == 0) {
            cross_cow_note_hard_(CrossCowHardReject::RemountFail);
            aura_unlock_workspace_write();
            return 0;
        }
    }
    stamp_closure_provenance_locked(cid);
    invalidate_closure_cache_for(static_cast<std::int64_t>(cid));
    aura_bump_cross_cow_soft_migrate_total();
    // Issue #2603: same-gen soft restamp counter (distinct from
    // cross_cow_soft_migrate_total which lumps all soft successes).
    // Cross-gen → CowGenMismatch hard (#2547) does NOT bump this
    // (only the all-soft counter above). Soft does NOT open
    // cross-workspace write (#2178/#2275 still fail-closed).
    aura_bump_cross_cow_soft_migrate_same_gen_total();
    aura_unlock_workspace_write();
    return 1;
}
// Issue #2272: per-closure env_generation setter (used by restamp
// on reemit + alloc). cid<0 / OOB is a no-op (returns 0 for OOB read).
extern "C" void aura_closure_set_env_gen(std::int64_t closure_id, std::uint64_t gen) {
    if (closure_id < 0)
        return;
    std::unique_lock<std::shared_mutex> tlock(g_closure_table_mtx);
    const auto cid = static_cast<std::size_t>(closure_id);
    if (cid >= g_closure_func_ids.size())
        return;
    if (cid >= g_closure_env_gen.size())
        g_closure_env_gen.resize(g_closure_func_ids.size(), 0);
    g_closure_env_gen[cid] = gen;
}
// Issue #2547: per-closure cow_gen_at_capture getter (Agent / tests).
extern "C" std::uint64_t aura_get_closure_cow_gen(std::int64_t closure_id) {
    if (closure_id < 0)
        return 0;
    std::shared_lock<std::shared_mutex> tlock(g_closure_table_mtx);
    const auto cid = static_cast<std::size_t>(closure_id);
    if (cid >= g_closure_cow_gens.size())
        return 0;
    if (cid < g_closure_freed.size() && g_closure_freed[cid] != 0)
        return 0;
    return g_closure_cow_gens[cid];
}
// Issue #2550: per-closure stable_func_id getter (Agent / tests).
// Named set_name stamps non-zero; anonymous remains 0.
extern "C" std::uint32_t aura_get_closure_stable_func_id(std::int64_t closure_id) {
    if (closure_id < 0)
        return 0;
    std::shared_lock<std::shared_mutex> tlock(g_closure_table_mtx);
    const auto cid = static_cast<std::size_t>(closure_id);
    if (cid >= g_closure_stable_func_ids.size())
        return 0;
    if (cid < g_closure_freed.size() && g_closure_freed[cid] != 0)
        return 0;
    return g_closure_stable_func_ids[cid];
}
// Issue #2550: test-only residual injector — simulate pre-#2550 sid=0
// named closures so #2175 backfill safety-net stays exercisable.
extern "C" void aura_test_force_closure_stable_func_id(std::int64_t closure_id, std::uint32_t sid) {
    if (closure_id < 0)
        return;
    std::unique_lock<std::shared_mutex> tlock(g_closure_table_mtx);
    const auto cid = static_cast<std::size_t>(closure_id);
    if (cid >= g_closure_func_ids.size())
        return;
    if (cid >= g_closure_stable_func_ids.size())
        g_closure_stable_func_ids.resize(g_closure_func_ids.size(), 0);
    g_closure_stable_func_ids[cid] = sid;
}
extern "C" std::uint64_t aura_closure_get_env_gen(std::int64_t closure_id) {
    if (closure_id < 0)
        return 0;
    std::shared_lock<std::shared_mutex> tlock(g_closure_table_mtx);
    const auto cid = static_cast<std::size_t>(closure_id);
    if (cid >= g_closure_env_gen.size())
        return 0;
    return g_closure_env_gen[cid];
}
// Issue #1709: func_ids is the canonical "slot allocated" length; envs
// (and other parallel columns) must be in range for capture/set_name.
static bool closure_slot_in_bounds(size_t cid) noexcept {
    // Issue #1709 / #1890: canonical width is func_ids; envs must match.
    return cid < g_closure_func_ids.size() && cid < g_closure_envs.size();
}
// Issue #1890: process-wide desync prevention counter (release-safe).
static std::atomic<std::uint64_t> g_closure_table_vector_desync_prevented{0};
static bool closure_vectors_consistent_unlocked() noexcept {
    const auto n = g_closure_func_ids.size();
    return g_closure_envs.size() == n && g_closure_is_arena.size() == n &&
           g_arena_closure_envs.size() == n && g_closure_names.size() == n &&
           g_closure_freed.size() == n && g_closure_bridge_epochs.size() == n &&
           g_closure_defuse_versions.size() == n &&
           g_closure_stable_func_ids.size() == n && // Issue #2092
           g_closure_must_deopt.size() == n &&      // Issue #2128
           g_closure_linear_state.size() == n &&    // Issue #2129
           g_closure_cow_gens.size() == n;          // Issue #2547
}
#ifndef NDEBUG
static void assert_closure_vectors_consistent() {
    // Internal column-width invariant. Compiled out of NDEBUG, same as assert.
    // AURA_COLD_CONTRACT is enforce in a debug build and a no-op if this
    // function is ever compiled with contracts explicitly off.
    AURA_COLD_CONTRACT(closure_vectors_consistent_unlocked());
}
#endif
extern "C" std::uint64_t aura_closure_table_vector_desync_prevented_total(void) {
    return g_closure_table_vector_desync_prevented.load(std::memory_order_relaxed);
}
// Issue #4036: owner-Evaluator principal for closure slot tenant stamps
// (same wiring as aura_jit_owner_require_effect; strong def in service.ixx,
// weak stub in aura_jit_prim_dispatch_stub.cpp; unwired → 0 = unstamped).
extern "C" std::uint64_t aura_jit_owner_capability_tenant(void) noexcept;
// Issue #1361: allocate or reuse a closure slot. Caller holds write lock.
// Issue #4036: tenant parameter — the owning principal to stamp. Production
// callers pass aura_jit_owner_capability_tenant() (owner Evaluator's
// capability_tenant_id_, the same principal require_effect records);
// aura_alloc_closure_tenant exists for test/tooling seams where ELF link
// order shadows the strong owner hook (light-link weak stub returns 0).
static int64_t alloc_closure_slot_locked(int64_t func_id, std::uint8_t is_arena,
                                         std::uint64_t owner_tenant) {
#ifndef NDEBUG
    assert_closure_vectors_consistent();
#endif
    if (!g_closure_free_list.empty()) {
        size_t cid = g_closure_free_list.back();
        g_closure_free_list.pop_back();
        if (cid < g_closure_freed.size())
            g_closure_freed[cid] = 0;
        g_closure_func_ids[cid] = func_id;
        g_closure_envs[cid].clear();
        g_closure_is_arena[cid] = is_arena;
        // Defensive: arena env should already be freed; free again if not.
        if (cid < g_arena_closure_envs.size() && g_arena_closure_envs[cid]) {
            ::aura::core::c_free(g_arena_closure_envs[cid]);
            g_arena_closure_envs[cid] = nullptr;
        }
        if (cid < g_arena_closure_env_sizes.size())
            g_arena_closure_env_sizes[cid] = 0;
        if (cid < g_closure_names.size())
            g_closure_names[cid].clear();
        // Issue #2092 / #2550: clear the legacy stable_func_id stamp on reuse
        // (the previous closure's stamp is no longer meaningful — the
        // new alloc starts fresh; aura_closure_set_name will re-stamp
        // it via aura_get_or_preserve_stable_func_id when the host wires
        // the define-time stable map).
        if (cid < g_closure_stable_func_ids.size())
            g_closure_stable_func_ids[cid] = 0;
        if (cid < g_closure_must_deopt.size())
            g_closure_must_deopt[cid] = 0; // Issue #2128
        closure_remount_fail_sticky_clear_unlocked(cid);
        closure_slot_foreign_clear_unlocked(cid);
        if (cid < g_closure_pure_anon_overflow_armed.size())
            g_closure_pure_anon_overflow_armed[cid] = 0; // #3323: fence not inherited
        if (cid < g_closure_linear_state.size())
            g_closure_linear_state[cid] = aura_get_aot_live_linear_state_fingerprint(); // #2129
        stamp_closure_provenance_locked(cid);
        stamp_closure_table_epoch_locked(cid);
        invalidate_closure_cache_for(static_cast<int64_t>(cid));
        // Issue #4036: restamp the owning principal on reuse (fresh grant
        // semantics — the previous owner never survives reuse).
        if (g_closure_tenants.size() < g_closure_func_ids.size())
            g_closure_tenants.resize(g_closure_func_ids.size(), 0);
        if (cid < g_closure_tenants.size())
            g_closure_tenants[cid] = owner_tenant;
        g_closure_reuse_total.fetch_add(1, std::memory_order_relaxed);
        return static_cast<int64_t>(cid);
    }
    int64_t id = static_cast<int64_t>(g_closure_func_ids.size());
    g_closure_func_ids.push_back(func_id);
    g_closure_envs.emplace_back();
    g_closure_is_arena.push_back(is_arena);
    g_arena_closure_envs.push_back(nullptr);
    g_arena_closure_env_sizes.push_back(0);
    g_closure_names.emplace_back();
    g_closure_freed.push_back(0);
    g_closure_bridge_epochs.push_back(jit_closure_bridge_stamp_now());
    g_closure_defuse_versions.push_back(aura_get_aot_defuse_version());
    g_closure_stable_func_ids.push_back(
        0);                            // Issue #2092/#2550: default 0 until named set_name stamps
    g_closure_must_deopt.push_back(0); // Issue #2128
    g_closure_linear_state.push_back(aura_get_aot_live_linear_state_fingerprint()); // Issue #2129
    g_closure_cow_gens.push_back(aura_get_live_workspace_cow_gen());                // Issue #2547
    g_closure_table_epochs.push_back(aura_aot_func_table_epoch());                  // Issue #3471
    // Issue #4036: stamp the owning principal at alloc — owner Evaluator's
    // capability_tenant_id_, the same principal require_effect records.
    g_closure_tenants.push_back(owner_tenant);
    return id;
}
int64_t aura_alloc_closure(int64_t func_id) {
    // Issue #157 Phase 2 + #1361: table mutex always; workspace write when hooks set.
    std::unique_lock<std::shared_mutex> tlock(g_closure_table_mtx);
    aura_lock_workspace_write();
    int64_t id =
        alloc_closure_slot_locked(func_id, /*is_arena=*/0, aura_jit_owner_capability_tenant());
    aura_unlock_workspace_write();
    return id;
}
int64_t aura_alloc_closure_arena(int64_t func_id) {
    std::unique_lock<std::shared_mutex> tlock(g_closure_table_mtx);
    aura_lock_workspace_write();
    int64_t id =
        alloc_closure_slot_locked(func_id, /*is_arena=*/1, aura_jit_owner_capability_tenant());
    aura_unlock_workspace_write();
    return id;
}
// Issue #4036: explicit-tenant alloc seam — same slot stamp point as
// aura_alloc_closure, for tests/tools whose link order shadows the strong
// owner hook (light-link weak stub returns 0 → unstamped). Not a second
// capability model: the same g_closure_tenants field, the same
// alloc_closure_slot_locked stamp, the same aura_free_closure_checked arms.
extern "C" int64_t aura_alloc_closure_tenant(int64_t func_id, std::uint64_t owner_tenant) {
    std::unique_lock<std::shared_mutex> tlock(g_closure_table_mtx);
    aura_lock_workspace_write();
    int64_t id = alloc_closure_slot_locked(func_id, /*is_arena=*/0, owner_tenant);
    aura_unlock_workspace_write();
    return id;
}
// Issue #1361: free one closure's env and mark slot reusable.
// Issue #4036: caller-facing entry keeps the legacy no-check shape
// (internal sweeps + JIT internals have no principal/face context and keep
// today's free); the closure:free! prim routes through
// aura_free_closure_checked.
void aura_free_closure(int64_t closure_id) {
    (void)aura_free_closure_checked(closure_id, /*caller_tenant=*/0, /*sandbox_mode=*/0);
}
// Issue #4036: isolation-checked free. Production face (sandbox_mode != 0 —
// Restricted/Strict, not Off): refuse a slot whose recorded principal is
// non-zero and differs from the caller (zero free), and fail closed on a
// legacy unstamped slot (tenant 0) under Strict / multi-tenant. Issue
// #4694: both refusals audit through aura_jit_owner_check_isolation, the
// same call as closure-capture, so the IsolationDeny row carries fiber id,
// mid, and tenant. The hook return is not the allow decision. Soft/Off
// (mode 0) keeps today's free and does not load the stamp. Principal is
// the same capability_tenant_id_ require_effect records (owner wiring).
// Returns 0 on free, nonzero deny code otherwise (2 = foreign slot, 3 =
// legacy unstamped under Strict/MT, 1 = bad id / out of range).
int aura_free_closure_checked(int64_t closure_id, std::uint64_t caller_tenant, int sandbox_mode) {
    closure_id = decode_jit_closure_id(closure_id);
    if (closure_id < 0)
        return 1;
    std::unique_lock<std::shared_mutex> tlock(g_closure_table_mtx);
    aura_lock_workspace_write();
    size_t cid = static_cast<size_t>(closure_id);
    if (cid >= g_closure_func_ids.size()) {
        aura_unlock_workspace_write();
        return 1;
    }
    // Idempotent: already freed
    if (cid < g_closure_freed.size() && g_closure_freed[cid] != 0) {
        aura_unlock_workspace_write();
        return 0;
    }
    // Issue #4036: production isolation arms — BEFORE any slot mutation
    // (env free, func_id -1, freed stamp all stay untouched on deny).
    if (sandbox_mode != 0) {
        const std::uint64_t slot_tenant =
            (cid < g_closure_tenants.size()) ? g_closure_tenants[cid] : 0;
        if (slot_tenant != 0 && slot_tenant != caller_tenant) {
            // Issue #4694: foreign-stamped slot, zero free. Audit matches
            // aura_closure_capture_checked (fiber id + mid + tenant).
            (void)aura_jit_owner_check_isolation(caller_tenant, slot_tenant,
                                                 aura::compiler::security::kEffectMutate,
                                                 "closure:free");
            aura_unlock_workspace_write();
            return 2;
        }
        if (slot_tenant == 0 && (::aura::core::sandbox::is_strict() ||
                                 ::aura::core::provenance::multi_tenant_env_active())) {
            // Legacy unstamped slot fails closed under Strict / multi-tenant.
            (void)aura_jit_owner_check_isolation(caller_tenant, slot_tenant,
                                                 aura::compiler::security::kEffectMutate,
                                                 "closure:free");
            aura_unlock_workspace_write();
            return 3;
        }
    }
    // Free arena-mode env buffer
    if (cid < g_arena_closure_envs.size() && g_arena_closure_envs[cid]) {
        ::aura::core::c_free(g_arena_closure_envs[cid]);
        g_arena_closure_envs[cid] = nullptr;
        if (cid < g_arena_closure_env_sizes.size())
            g_arena_closure_env_sizes[cid] = 0;
    }
    // Free heap-mode env vector capacity
    if (cid < g_closure_envs.size()) {
        g_closure_envs[cid].clear();
        g_closure_envs[cid].shrink_to_fit();
    }
    if (cid < g_closure_func_ids.size())
        g_closure_func_ids[cid] = -1; // refuse call via func_id path
    if (cid < g_closure_is_arena.size())
        g_closure_is_arena[cid] = 0;
    if (cid < g_closure_names.size())
        g_closure_names[cid].clear();
    if (cid < g_closure_bridge_epochs.size())
        g_closure_bridge_epochs[cid] = 0;
    if (cid < g_closure_table_epochs.size())
        g_closure_table_epochs[cid] = 0; // Issue #3471
    if (cid < g_closure_defuse_versions.size())
        g_closure_defuse_versions[cid] = 0;
    if (cid < g_closure_must_deopt.size())
        g_closure_must_deopt[cid] = 0; // Issue #2128
    closure_remount_fail_sticky_clear_unlocked(cid);
    closure_slot_foreign_clear_unlocked(cid);
    if (cid < g_closure_pure_anon_overflow_armed.size())
        g_closure_pure_anon_overflow_armed[cid] = 0; // #3323: fence dies with slot
    if (cid < g_closure_linear_state.size())
        g_closure_linear_state[cid] = 0; // Issue #2129
    if (cid < g_closure_cow_gens.size())
        g_closure_cow_gens[cid] = 0; // Issue #2547
    if (cid >= g_closure_freed.size())
        g_closure_freed.resize(g_closure_func_ids.size(), 0);
    // Issue #1708 / #1890: push free_list FIRST, then mark freed=1.
    // If push_back throws (e.g. bad_alloc), freed stays 0 → no permanent
    // "freed but not reusable" slot leak. Under unique table lock, no
    // concurrent alloc can pop a half-freed cid between these two stores.
    if (!closure_vectors_consistent_unlocked()) {
        g_closure_table_vector_desync_prevented.fetch_add(1, std::memory_order_relaxed);
        // Still attempt free_list + freed mark for this cid when in bounds.
    }
    g_closure_free_list.push_back(cid);
    g_closure_freed[cid] = 1;
    invalidate_closure_cache_for(closure_id);
    g_closure_free_total.fetch_add(1, std::memory_order_relaxed);
    aura_unlock_workspace_write();
    return 0;
}
std::uint64_t aura_closure_free_total() {
    return g_closure_free_total.load(std::memory_order_relaxed);
}
std::uint64_t aura_closure_reuse_total() {
    return g_closure_reuse_total.load(std::memory_order_relaxed);
}
std::size_t aura_closure_slot_count() {
    std::shared_lock<std::shared_mutex> tlock(g_closure_table_mtx);
    return g_closure_func_ids.size();
}
std::size_t aura_closure_live_count() {
    std::shared_lock<std::shared_mutex> tlock(g_closure_table_mtx);
    std::size_t live = 0;
    for (size_t i = 0; i < g_closure_func_ids.size(); ++i) {
        if (i >= g_closure_freed.size() || g_closure_freed[i] == 0)
            ++live;
    }
    return live;
}
int aura_closure_is_freed(int64_t closure_id) {
    closure_id = decode_jit_closure_id(closure_id);
    if (closure_id < 0)
        return 1;
    std::shared_lock<std::shared_mutex> tlock(g_closure_table_mtx);
    size_t cid = static_cast<size_t>(closure_id);
    if (cid >= g_closure_func_ids.size())
        return 1;
    return (cid < g_closure_freed.size() && g_closure_freed[cid] != 0) ? 1 : 0;
}
// Issue #2234: capture detection body (no lock). Caller must hold
// shared or exclusive g_closure_table_mtx, or accept a data race for
// best-effort probes.
static int aura_closure_has_env_or_linear_captures_unlocked(std::int64_t closure_id) {
    if (closure_id < 0)
        return 0;
    const auto cid = static_cast<std::size_t>(closure_id);
    if (cid >= g_closure_func_ids.size())
        return 0;
    if (cid < g_closure_freed.size() && g_closure_freed[cid] != 0)
        return 0;
    const bool has_env =
        cid < g_closure_defuse_versions.size() && g_closure_defuse_versions[cid] != 0;
    const bool has_linear = cid < g_closure_linear_state.size() && g_closure_linear_state[cid] != 0;
    // Issue #2272: env_gen counts as an env capture (real env-frame
    // generation axis). Without this, newly-stamped closures skip
    // remount entirely even when env_gen differs from live.
    const bool has_env_gen = cid < g_closure_env_gen.size() && g_closure_env_gen[cid] != 0;
    return (has_env || has_env_gen || has_linear) ? 1 : 0;
}
// Public C ABI: shared lock. Reemit path uses unlocked form (holds exclusive).
extern "C" int aura_closure_has_env_or_linear_captures(std::int64_t closure_id) {
    std::shared_lock<std::shared_mutex> tlock(g_closure_table_mtx);
    return aura_closure_has_env_or_linear_captures_unlocked(closure_id);
}
// Issue #2297: densify object_remap context for structural capture-cell
// remount. Published by RootRemapPass / tests; consulted after env_gen
// PRIMARY OK. Empty map → zero extra work (AC3).
namespace densify_remap_detail {
    inline std::mutex& mtx() {
        static std::mutex m;
        return m;
    }
    inline std::unordered_map<void*, void*>& object_remap() {
        static std::unordered_map<void*, void*> m;
        return m;
    }
    inline std::unordered_set<void*>& densify_candidates() {
        static std::unordered_set<void*> s;
        return s;
    }
} // namespace densify_remap_detail
static void* densify_cell_ptr_(int64_t cell) noexcept {
    if (cell == 0)
        return nullptr;
    return aura::compiler::ptr_from_i64(cell);
}
// Issue #4046: install this window's pairs without dropping a previous
// tombstone that a closure cell still holds. Rewrite cells that hit the
// incoming pairs first (table lock held). A cell still equal to an old
// key afterwards → MustDeopt, and that key stays in the mirror.
// `incoming` empty keeps only those still-referenced previous keys.
static void publish_densify_mirror_(const std::unordered_map<void*, void*>& incoming) {
    std::unique_lock<std::shared_mutex> tlock(g_closure_table_mtx);
    std::scoped_lock dlock(densify_remap_detail::mtx());
    const auto nclos = g_closure_func_ids.size();
    if (g_closure_must_deopt.size() < nclos)
        g_closure_must_deopt.resize(nclos, 0);
    std::uint64_t ok_n = 0;
    for (std::size_t cid = 0; cid < nclos; ++cid) {
        if (cid < g_closure_freed.size() && g_closure_freed[cid] != 0)
            continue;
        auto rewrite = [&](int64_t& cell) {
            void* p = densify_cell_ptr_(cell);
            if (!p)
                return;
            auto it = incoming.find(p);
            if (it == incoming.end() || it->second == nullptr)
                return;
            cell = aura::compiler::i64_from_ptr(it->second);
            ++ok_n;
        };
        if (cid < g_closure_envs.size()) {
            for (int64_t& cell : g_closure_envs[cid])
                rewrite(cell);
        }
        if (cid < g_arena_closure_envs.size() && g_arena_closure_envs[cid]) {
            const std::size_t asz =
                cid < g_arena_closure_env_sizes.size() ? g_arena_closure_env_sizes[cid] : 0;
            int64_t* env = g_arena_closure_envs[cid];
            for (std::size_t i = 0; i < asz; ++i)
                rewrite(env[i]);
        }
    }
    if (ok_n)
        aura_bump_closure_capture_cell_remap_ok_total(ok_n);
    auto published = incoming;
    const auto& prev = densify_remap_detail::object_remap();
    for (std::size_t cid = 0; cid < nclos; ++cid) {
        if (cid < g_closure_freed.size() && g_closure_freed[cid] != 0)
            continue;
        auto consider = [&](int64_t cell) {
            void* p = densify_cell_ptr_(cell);
            if (!p)
                return;
            auto pit = prev.find(p);
            if (pit != prev.end()) {
                if (!published.contains(p))
                    published.emplace(p, pit->second);
                if (cid < g_closure_must_deopt.size())
                    g_closure_must_deopt[cid] = 1;
            }
            if (incoming.contains(p) && cid < g_closure_must_deopt.size())
                g_closure_must_deopt[cid] = 1;
        };
        if (cid < g_closure_envs.size()) {
            for (int64_t cell : g_closure_envs[cid])
                consider(cell);
        }
        if (cid < g_arena_closure_envs.size() && g_arena_closure_envs[cid]) {
            const std::size_t asz =
                cid < g_arena_closure_env_sizes.size() ? g_arena_closure_env_sizes[cid] : 0;
            const int64_t* env = g_arena_closure_envs[cid];
            for (std::size_t i = 0; i < asz; ++i)
                consider(env[i]);
        }
    }
    densify_remap_detail::object_remap() = std::move(published);
}
extern "C" void aura_set_densify_object_remap(const void* const* olds, const void* const* news,
                                              std::size_t n) {
    if (!olds || !news || n == 0) {
        std::scoped_lock lock(densify_remap_detail::mtx());
        densify_remap_detail::object_remap().clear();
        return;
    }
    std::unordered_map<void*, void*> incoming;
    incoming.reserve(n * 2);
    for (std::size_t i = 0; i < n; ++i) {
        if (olds[i])
            incoming[const_cast<void*>(olds[i])] = const_cast<void*>(news[i]);
    }
    publish_densify_mirror_(incoming);
}
// Issue #4046: empty RootRemapPass publish. Drop tombstones no live cell
// still holds; keep the rest and MustDeopt those closures. Not the test
// hard-clear (aura_clear_densify_object_remap).
extern "C" void aura_densify_mirror_retain_live_keys(void) {
    publish_densify_mirror_({});
}
extern "C" void aura_clear_densify_object_remap(void) {
    std::scoped_lock lock(densify_remap_detail::mtx());
    densify_remap_detail::object_remap().clear();
}
extern "C" void aura_set_densify_candidates(const void* const* cands, std::size_t n) {
    std::scoped_lock lock(densify_remap_detail::mtx());
    auto& s = densify_remap_detail::densify_candidates();
    s.clear();
    if (!cands || n == 0)
        return;
    s.reserve(n * 2);
    for (std::size_t i = 0; i < n; ++i) {
        if (cands[i])
            s.insert(const_cast<void*>(cands[i]));
    }
}
extern "C" void aura_clear_densify_candidates(void) {
    std::scoped_lock lock(densify_remap_detail::mtx());
    densify_remap_detail::densify_candidates().clear();
}
// Issue #4045: one env-cell span for remount and the native refuse.
// Non-escaping closures (aura_alloc_closure_arena) store captures in
// g_arena_closure_envs, bounded by g_arena_closure_env_sizes. Heap
// closures stay on g_closure_envs (#3972). One cid walks one store.
// Integer cells that are not remap keys never hit the map.
struct ClosureEnvCellSpan {
    int64_t* data = nullptr;
    std::size_t n = 0;
};
static ClosureEnvCellSpan closure_env_cells_for_densify_(std::size_t cid) noexcept {
    const bool is_arena = cid < g_closure_is_arena.size() && g_closure_is_arena[cid] != 0;
    if (is_arena && cid < g_arena_closure_envs.size() && g_arena_closure_envs[cid]) {
        const std::size_t asz =
            cid < g_arena_closure_env_sizes.size() ? g_arena_closure_env_sizes[cid] : 0;
        return {g_arena_closure_envs[cid], asz};
    }
    if (cid < g_closure_envs.size()) {
        auto& env = g_closure_envs[cid];
        return {env.data(), env.size()};
    }
    return {};
}
// Issue #5714: expose JIT closure capture cells to Evaluator::arena_promote_value
// so arena-allocated strings/vectors/hashes captured by a JIT closure are promoted.
extern "C" std::size_t aura_jit_closure_env_snapshot(std::uint64_t cid,
                                                     std::int64_t** out_ptr) noexcept {
    if (!out_ptr)
        return 0;
    const auto span = closure_env_cells_for_densify_(static_cast<std::size_t>(cid));
    *out_ptr = span.data;
    return span.n;
}
// Issue #2297: rewrite capture cells through densify object_remap.
// Cells are int64_t; raw create-object pointers stored as bit patterns
// match remap keys exactly. Non-pointer values never hit the map → skip.
// Issue #4045: arena and heap share closure_env_cells_for_densify_.
// Returns 1 on success, 0 on fail-closed (unmapped densify candidate).
static int remount_capture_cells_via_densify_(std::size_t cid) {
    std::unordered_map<void*, void*> remap_copy;
    std::unordered_set<void*> cand_copy;
    {
        std::scoped_lock lock(densify_remap_detail::mtx());
        if (densify_remap_detail::object_remap().empty() &&
            densify_remap_detail::densify_candidates().empty())
            return 1; // AC3: zero work
        remap_copy = densify_remap_detail::object_remap();
        cand_copy = densify_remap_detail::densify_candidates();
    }
    // Merge remap keys into candidates for fail-closed checks.
    cand_copy.insert_range(remap_copy | std::views::keys); // #4936: set union, order-free
    // Caller holds exclusive g_closure_table_mtx, so the span stays stable
    // while cells are rewritten.
    const auto cells = closure_env_cells_for_densify_(cid);
    std::uint64_t ok_n = 0;
    for (std::size_t i = 0; i < cells.n; ++i) {
        int64_t& cell = cells.data[i];
        if (cell == 0)
            continue;
        void* as_ptr = aura::compiler::ptr_from_i64(cell);
        auto it = remap_copy.find(as_ptr);
        if (it != remap_copy.end()) {
            cell = aura::compiler::i64_from_ptr(it->second);
            ++ok_n;
            continue;
        }
        // Unmapped densify candidate → fail closed (MustDeopt path).
        if (cand_copy.find(as_ptr) != cand_copy.end()) {
            aura_bump_closure_capture_cell_remap_fail_total(1);
            return 0;
        }
    }
    if (ok_n)
        aura_bump_closure_capture_cell_remap_ok_total(ok_n);
    return 1;
}
// Issue #3972: JIT densify-stale refuse remap arm. #3948's helper consult
// runs window + LCP only — the remap half needs an ast::ASTArena* the
// dispatch TU never holds, so an empty Closure + nullptr arena skipped it
// and a native invoke kept running while its tracked key was a this-window
// tombstone (UAF-adjacent). The native invoke's tracked keys are the
// closure's env cells — int64 bit patterns that match the #2297 densify
// object_remap keys exactly (the same surface remount_capture_cells_via
// _densify_ rewrites, same map instance). A tombstone hit leaves native so
// the TW interpreter side remaps through cl_copy. Production-only callers;
// empty mirror is the quiet fast path. Not keyed on JIT table epoch.
// Issue #4045: same span as remount — arena cells are the tracked keys
// for non-escaping closures (heap vector at those cids stays empty).
// Issue #4046: cell address resolves in any live arena's last_object_remap_.
// Both stores. Null Closure::owner_arena is not an allow. Caller is the
// production gate (Soft never reaches this).
static bool closure_env_cells_hit_any_arena_remap_(std::size_t cid) {
    auto hit = [](int64_t cell) {
        if (cell == 0)
            return false;
        void* p = aura::compiler::ptr_from_i64(cell);
        return aura_any_live_arena_resolves_object(p) != 0;
    };
    if (cid < g_closure_envs.size()) {
        for (const int64_t cell : g_closure_envs[cid]) {
            if (hit(cell))
                return true;
        }
    }
    if (cid < g_arena_closure_envs.size() && g_arena_closure_envs[cid]) {
        const std::size_t asz =
            cid < g_arena_closure_env_sizes.size() ? g_arena_closure_env_sizes[cid] : 0;
        const int64_t* env = g_arena_closure_envs[cid];
        for (std::size_t i = 0; i < asz; ++i) {
            if (hit(env[i]))
                return true;
        }
    }
    return false;
}
static bool closure_env_cells_hit_window_remap_(std::size_t cid) {
    std::scoped_lock lock(densify_remap_detail::mtx());
    const auto& remap = densify_remap_detail::object_remap();
    if (remap.empty())
        return false;
    const auto cells = closure_env_cells_for_densify_(cid);
    for (std::size_t i = 0; i < cells.n; ++i) {
        const auto cell = cells.data[i];
        if (cell == 0)
            continue;
        if (remap.count(aura::compiler::ptr_from_i64(cell)) != 0)
            return true;
    }
    return false;
}
// Issue #2234 + #2272 + #2297 + #2894: remount body. Caller must hold exclusive
// g_closure_table_mtx when densify remap may rewrite g_closure_envs
// (or accept shared for fingerprint-only when densify empty).
// #2894: stamp last RemountFailReason on every fail path (Ok never written
// here — success is zero-cost, no store).
static int aura_remount_closure_captures_unlocked(std::int64_t closure_id,
                                                  std::uint64_t live_env_gen,
                                                  std::uint8_t linear_fp) {
    if (closure_id < 0) {
        aura_note_remount_fail_reason(static_cast<std::uint8_t>(RemountFailReason::Other));
        return 0;
    }
    const auto cid = static_cast<std::size_t>(closure_id);
    if (cid >= g_closure_func_ids.size()) {
        aura_note_remount_fail_reason(static_cast<std::uint8_t>(RemountFailReason::Other));
        return 0;
    }
    if (cid < g_closure_freed.size() && g_closure_freed[cid] != 0) {
        aura_note_remount_fail_reason(static_cast<std::uint8_t>(RemountFailReason::Other));
        return 0;
    }
    // Issue #2272 PRIMARY axis: env_generation_ stamp vs live.
    // Cell remap only runs after env_gen OK (AC2).
    const auto cid_env_gen = cid < g_closure_env_gen.size() ? g_closure_env_gen[cid] : 0;
    if (cid_env_gen != 0 && cid_env_gen != live_env_gen) {
        aura_bump_closure_capture_env_gen_mismatch_total(1);
        aura_note_remount_fail_reason(static_cast<std::uint8_t>(RemountFailReason::EnvGen));
        return 0;
    }
    const auto cid_defuse =
        cid < g_closure_defuse_versions.size() ? g_closure_defuse_versions[cid] : 0;
    const auto cid_linear = cid < g_closure_linear_state.size() ? g_closure_linear_state[cid] : 0;
    // Issue #2234: defuse axis is host defuse_version, not env_frame.
    // live_env_gen is the #2272 PRIMARY env axis (checked above).
    const auto live_defuse = aura_get_aot_defuse_version();
    const bool env_ok = (cid_defuse == 0) || (cid_defuse == live_defuse);
    const bool linear_ok = (cid_linear == 0) || (cid_linear == linear_fp);
    // Issue #2894: split Defuse vs Linear so Agents can branch without
    // correlating separate counters. Prefer Defuse when both drift.
    if (!env_ok) {
        aura_note_remount_fail_reason(static_cast<std::uint8_t>(RemountFailReason::Defuse));
        return 0;
    }
    if (!linear_ok) {
        aura_note_remount_fail_reason(static_cast<std::uint8_t>(RemountFailReason::Linear));
        return 0;
    }
    // Issue #2297: structural capture-cell remount (after fingerprint OK).
    if (remount_capture_cells_via_densify_(cid) == 0) {
        aura_note_remount_fail_reason(static_cast<std::uint8_t>(RemountFailReason::DensifyCell));
        return 0;
    }
    // Issue #4417: a later success is the only heal for a remount-fail belt.
    // Issue #4418: that success must not clear a foreign jit slot.
    if (closure_remount_fail_sticky_unlocked(cid)) {
        closure_remount_fail_sticky_clear_unlocked(cid);
        if (!closure_slot_foreign_unlocked(cid) && cid < g_closure_must_deopt.size())
            g_closure_must_deopt[cid] = 0;
    }
    return 1;
}
// Public C ABI: takes exclusive table lock (may rewrite capture cells).
// Issue #4246: under production_defaults_active the bare ABI is a thin
// wrapper over remount_or_force_deopt (#2503) so half-remount cannot
// leave MustDeopt=0 / deopt_pending unset. Soft/Off keeps pure remount
// for unit tests that probe remount mechanics alone.
extern "C" int aura_remount_closure_captures(std::int64_t closure_id, std::uint64_t live_env_gen,
                                             std::uint8_t linear_fp) {
    if (aura::compiler::typed_audit::production_defaults_active()) {
        std::unique_lock<std::shared_mutex> tlock(g_closure_table_mtx);
        return remount_or_force_deopt_unlocked(closure_id, live_env_gen, linear_fp,
                                               aura_aot_func_table_epoch());
    }
    std::unique_lock<std::shared_mutex> tlock(g_closure_table_mtx);
    return aura_remount_closure_captures_unlocked(closure_id, live_env_gen, linear_fp);
}
// Issue #2503: unified remount-fail transaction.
// Any remount fail (env_gen PRIMARY / defuse / linear / densify cell remap)
// → MustDeopt + batch_deopt_for(name when present). Distinct counters still
// bump inside remount (env_gen_mismatch / cell_remap_fail); this path adds
// the shared force-deopt outcome so no half-remount leaves native live.
// Caller must hold exclusive g_closure_table_mtx.
static int remount_or_force_deopt_unlocked(std::int64_t closure_id, std::uint64_t live_env_gen,
                                           std::uint8_t linear_fp,
                                           std::uint64_t batch_deopt_epoch) noexcept {
    if (aura_remount_closure_captures_unlocked(closure_id, live_env_gen, linear_fp) != 0) {
        aura_bump_closure_capture_remount_ok_total(1);
        return 1;
    }
    if (closure_id < 0)
        return 0;
    const auto cid = static_cast<std::size_t>(closure_id);
    if (cid >= g_closure_func_ids.size())
        return 0;
    // Ensure MustDeopt column covers this slot (resize under exclusive lock).
    if (g_closure_must_deopt.size() <= cid)
        g_closure_must_deopt.resize(g_closure_func_ids.size(), 0);
    g_closure_must_deopt[cid] = 1;
    closure_remount_fail_sticky_note_unlocked(cid); // Issue #4417
    if (cid < g_closure_names.size() && !g_closure_names[cid].empty()) {
        aura_jit_batch_deopt_for(g_closure_names[cid].c_str(), batch_deopt_epoch);
    }
    aura_bump_closure_capture_remount_fail_total(1);
    return 0;
}
// Public C ABI: exclusive table lock + remount_or_force_deopt_unlocked.
extern "C" int aura_remount_or_force_deopt(std::int64_t closure_id, std::uint64_t live_env_gen,
                                           std::uint8_t linear_fp) {
    std::unique_lock<std::shared_mutex> tlock(g_closure_table_mtx);
    return remount_or_force_deopt_unlocked(closure_id, live_env_gen, linear_fp,
                                           aura_aot_func_table_epoch());
}
// Issue #2602: same shape as remount_or_force_deopt_unlocked but does
// NOT bump closure_capture_remount_ok_total / _fail_total (those are
// reserved for the call-time / JIT-driven path). The sync walk tracks
// ok/fail locally and bumps live_closure_sync_remount_* instead.
// Caller must hold exclusive g_closure_table_mtx.
static int remount_or_force_deopt_unlocked_no_call_time_counter(
    std::int64_t closure_id, std::uint64_t live_env_gen, std::uint8_t linear_fp,
    std::uint64_t batch_deopt_epoch) noexcept {
    if (aura_remount_closure_captures_unlocked(closure_id, live_env_gen, linear_fp) != 0)
        return 1;
    if (closure_id < 0)
        return 0;
    const auto cid = static_cast<std::size_t>(closure_id);
    if (cid >= g_closure_func_ids.size())
        return 0;
    if (g_closure_must_deopt.size() <= cid)
        g_closure_must_deopt.resize(g_closure_func_ids.size(), 0);
    g_closure_must_deopt[cid] = 1; // Issue #3060: residual / drain fail-closed
    // Issue #4417: remount-fail stays until a later success.
    closure_remount_fail_sticky_note_unlocked(cid);
    if (cid < g_closure_names.size() && !g_closure_names[cid].empty())
        aura_jit_batch_deopt_for(g_closure_names[cid].c_str(), batch_deopt_epoch);
    // NOTE: NO call-time counter bumps here (sync path has its own).
    return 0;
}
// Issue #2602: synchronous remount walk for named live closures
// (stable_func_id != 0). Called from aura_reemit_aot_for_dirty after
// aura_remap_live_closures_after_reemit to close the MustDeopt window
// between reemit and first call. Walks all live closures with sid != 0
// and calls remount_or_force_deopt_unlocked_no_call_time_counter for
// each (MustDeopt + batch_deopt_for already applied on fail inside
// #2503 shared path). Anonymous (sid=0) stay on the existing
// call-time path — no sync walk contribution. Issue #3060: pure-anon
// still never enters this named walk.
// Bumps live_closure_sync_remount_ok_total / _fail_total (distinct
// from call-time closure_capture_remount_ok_total / _fail_total).
// Soft zero-cost when no live named closures (decide path
// short-circuits before the inner loop).
extern "C" void aura_sync_remount_named_live_closures(std::uint64_t* ok_count,
                                                      std::uint64_t* fail_count) {
    std::uint64_t ok = 0;
    std::uint64_t fail = 0;
    {
        std::unique_lock<std::shared_mutex> tlock;
        if (!lock_closure_table_under_workspace(tlock))
            return;
        aura_lock_workspace_write();
        const std::size_t nslots = g_closure_func_ids.size();
        if (nslots == 0) {
            aura_unlock_workspace_write();
            if (ok_count)
                *ok_count = 0;
            if (fail_count)
                *fail_count = 0;
            return;
        }
        // Ensure parallel vectors are sized (older snapshots / tests).
        if (g_closure_stable_func_ids.size() < nslots)
            g_closure_stable_func_ids.resize(nslots, 0);
        if (g_closure_must_deopt.size() < nslots)
            g_closure_must_deopt.resize(nslots, 0);
        const std::uint64_t live_env = aura_get_aot_live_env_frame_version();
        const std::uint64_t table_epoch = aura_aot_func_table_epoch();
        // Issue #4075: same fingerprint as aura_remap_live_closures_after_reemit.
        // Passing 0 fails every non-zero g_closure_linear_state and re-arms deopt.
        const auto linear_fp = aura_get_aot_live_linear_state_fingerprint();
        for (std::size_t cid = 0; cid < nslots; ++cid) {
            if (cid < g_closure_freed.size() && g_closure_freed[cid] != 0)
                continue;
            // Only named closures with non-zero sid — anonymous stay on
            // the existing call-time MustDeopt-on-touch path (#2550).
            const std::uint32_t sid = g_closure_stable_func_ids[cid];
            if (sid == 0)
                continue;
            if (remount_or_force_deopt_unlocked_no_call_time_counter(
                    static_cast<std::int64_t>(cid), live_env, linear_fp, table_epoch) != 0)
                ++ok;
            else
                ++fail;
        }
        aura_unlock_workspace_write();
    }
    aura_bump_live_closure_sync_remount_totals(ok, fail);
    if (ok_count)
        *ok_count = ok;
    if (fail_count)
        *fail_count = fail;
}
// Issue #2637: env opt-in flag for anonymous / residual sync remount
// on reemit. Default OFF (per AC1) — preserves today's call-time
// MustDeopt for anon / residual closures (#2550 / #2605). When ON,
// reemit success path runs aura_sync_remount_anon_live_closures
// alongside the named walk to close the first-call MustDeopt window
// for the sid == 0 branch. Soft / sandbox off: default OFF, no
// extra work. Production Restricted opt-in: set AURA_SYNC_REMOUNT_ANON=1
// or rely on the strong-def default at compile time. Cached on first
// call so the env lookup runs at most once per process.
// Issue #2666: production-default ON closes the residual first-call
// MustDeopt window for sid == 0 under sustained mutation. When env
// is unset AND production_defaults_active() is true, return 1
// (enabled). Explicit env=0 / off / false still forces off under
// production (operator override). Soft / sandbox / tests remains OFF
// (preserve #2637 AC1).
extern "C" int aura_sync_remount_anon_enabled_default() {
    static const int cached = []() {
        const char* e = ::aura::config::raw(::aura::config::Key::AURA_SYNC_REMOUNT_ANON);
        if (e && *e) {
            // Issue #2637: explicit env always wins (operator override).
            const std::string s(e);
            const bool enabled =
                !(s == "0" || s == "off" || s == "false" || s == "Off" || s == "OFF");
            return enabled ? 1 : 0;
        }
        // Issue #2666: env unset → fall back to production_defaults_active().
        // Soft / sandbox / tests stays 0; production Restricted → 1.
        return aura::compiler::typed_audit::production_defaults_active() ? 1 : 0;
    }();
    return cached;
}
// Issue #2638: env opt-in flag for residual sid=0 cap. Default 256
// (production-safe per AC1) — clamps sustained residual growth so
// the one-shot backfill cannot invent unlimited new ids under
// long-running self-mod + reemit + occasional name-fallback edge
// cases. Set AURA_RESIDUAL_SID0_CAP=0 (or "off" / "unlimited") for
// Soft / sandbox=off / tests where the cap is observe-only. Cached
// on first call so the env lookup runs at most once per process.
extern "C" std::uint64_t aura_residual_sid0_cap_default() {
    static const std::uint64_t cached = []() -> std::uint64_t {
        const char* e = ::aura::config::raw(::aura::config::Key::AURA_RESIDUAL_SID0_CAP);
        if (!e || *e == '\0')
            return ::aura::scale::kTwoHundredFiftySix; // production-safe default per
                                                       // AC1
        const std::string s(e);
        if (s == "0" || s == "off" || s == "unlimited")
            return 0; // unlimited (Soft / sandbox=off / tests)
        try {
            return static_cast<std::uint64_t>(std::stoull(s));
        } catch (const std::invalid_argument&) {
            // std::stoull throws invalid_argument when no conversion could be
            // performed (non-numeric env value). Return production default.
            return ::aura::scale::kTwoHundredFiftySix;
        } catch (const std::out_of_range&) {
            // std::stoull throws out_of_range when the converted value would
            // fall out of the range of the result type. Return production
            // default.
            return ::aura::scale::kTwoHundredFiftySix;
        }
    }();
    return cached;
}
// Issue #2637: anon / residual sync remount walk (sid == 0 branch).
// Mirrors aura_sync_remount_named_live_closures (#2602) but filters
// on the opposite sid. Closes the first-call MustDeopt window for
// anon / residual closures under AURA_SYNC_REMOUNT_ANON=1. Bumps
// live_closure_sync_remount_anon_ok_total / _fail_total (distinct
// from named sync counters — never double-counts because named /
// anon paths filter on the opposite sid). Soft zero-cost when env
// off (call site gates before this) OR no live anonymous closures
// (nslots==0 short-circuit same as named path).
extern "C" void aura_sync_remount_anon_live_closures(std::uint64_t* ok_count,
                                                     std::uint64_t* fail_count) {
    std::uint64_t ok = 0;
    std::uint64_t fail = 0;
    {
        std::unique_lock<std::shared_mutex> tlock;
        if (!lock_closure_table_under_workspace(tlock))
            return;
        aura_lock_workspace_write();
        const std::size_t nslots = g_closure_func_ids.size();
        if (nslots == 0) {
            aura_unlock_workspace_write();
            if (ok_count)
                *ok_count = 0;
            if (fail_count)
                *fail_count = 0;
            return;
        }
        if (g_closure_stable_func_ids.size() < nslots)
            g_closure_stable_func_ids.resize(nslots, 0);
        if (g_closure_must_deopt.size() < nslots)
            g_closure_must_deopt.resize(nslots, 0);
        const std::uint64_t live_env = aura_get_aot_live_env_frame_version();
        const std::uint64_t table_epoch = aura_aot_func_table_epoch();
        // Issue #4075: same live fingerprint as the named sync walk.
        const auto linear_fp = aura_get_aot_live_linear_state_fingerprint();
        for (std::size_t cid = 0; cid < nslots; ++cid) {
            if (cid < g_closure_freed.size() && g_closure_freed[cid] != 0)
                continue;
            // Only anonymous / residual closures with sid == 0 — named
            // closures stay on the #2602 named sync walk (above).
            const std::uint32_t sid = g_closure_stable_func_ids[cid];
            if (sid != 0)
                continue;
            if (remount_or_force_deopt_unlocked_no_call_time_counter(
                    static_cast<std::int64_t>(cid), live_env, linear_fp, table_epoch) != 0)
                ++ok;
            else
                ++fail;
        }
        aura_unlock_workspace_write();
    }
    aura_bump_live_closure_sync_remount_anon_totals(ok, fail);
    if (ok_count)
        *ok_count = ok;
    if (fail_count)
        *fail_count = fail;
}
// Issue #2691: captured-only anon sync remount walk (sid==0 && has env/linear).
// Filters the anon walk further: only process closures that *have*
// env/linear captures. AC1 (anon with capture → reemit ok advances
// MustDeopt) / AC2 (pure anon, no captures → counter stable, not
// double-counted with the full anon walk). Distinct counters so Agents
// can distinguish "must remount" (captured) from "touch-time policy"
// (pure anon). Bumps live_closure_sync_remount_anon_captured_ok_total
// / _fail_total. Soft zero-cost when env off (call site gates before
// this) OR no live captured anon closures (nslots==0 short-circuit
// same as anon path). Preserves #2602 named path + #2637/#2666 full
// anon walk.
// Issue #2714: production-default captured-only anon sync remount
// (AC1 prod-default enabled / AC2 pure-anon skip / AC3 named unchanged /
// AC4 soft zero-cost / AC5 additive no-regression).
extern "C" void aura_sync_remount_anon_captured_live_closures(std::uint64_t* ok_count,
                                                              std::uint64_t* fail_count) {
    std::uint64_t ok = 0;
    std::uint64_t fail = 0;
    {
        std::unique_lock<std::shared_mutex> tlock;
        if (!lock_closure_table_under_workspace(tlock))
            return;
        aura_lock_workspace_write();
        const std::size_t nslots = g_closure_func_ids.size();
        if (nslots == 0) {
            aura_unlock_workspace_write();
            if (ok_count)
                *ok_count = 0;
            if (fail_count)
                *fail_count = 0;
            return;
        }
        if (g_closure_stable_func_ids.size() < nslots)
            g_closure_stable_func_ids.resize(nslots, 0);
        if (g_closure_must_deopt.size() < nslots)
            g_closure_must_deopt.resize(nslots, 0);
        const std::uint64_t live_env = aura_get_aot_live_env_frame_version();
        const std::uint64_t table_epoch = aura_aot_func_table_epoch();
        // Issue #4075: same live fingerprint as the named sync walk.
        const auto linear_fp = aura_get_aot_live_linear_state_fingerprint();
        for (std::size_t cid = 0; cid < nslots; ++cid) {
            if (cid < g_closure_freed.size() && g_closure_freed[cid] != 0)
                continue;
            // Only anonymous / residual closures with sid == 0 — named
            // closures stay on the #2602 named sync walk (above).
            const std::uint32_t sid = g_closure_stable_func_ids[cid];
            if (sid != 0)
                continue;
            // Issue #2691: captured-only filter. Skip anon closures that
            // have no env/linear captures (pure anon / touch-time policy
            // path #2550/#2605). The captured walk is the only path
            // where reemit must race the first call to avoid MustDeopt.
            if (!aura_closure_has_env_or_linear_captures_unlocked(static_cast<std::int64_t>(cid)))
                continue;
            if (remount_or_force_deopt_unlocked_no_call_time_counter(
                    static_cast<std::int64_t>(cid), live_env, linear_fp, table_epoch) != 0)
                ++ok;
            else
                ++fail;
        }
        aura_unlock_workspace_write();
    }
    aura_bump_live_closure_sync_remount_anon_captured_totals(ok, fail);
    if (ok_count)
        *ok_count = ok;
    if (fail_count)
        *fail_count = fail;
}
// Issue #2893: fixed budget base (non-adaptive) — used by the bridge to
// shrink back under storm throttle. Env exact value wins; unset →
// production 64 / Soft 0 (the #2850 fixed semantics).
extern "C" std::uint64_t aura_sync_remount_pure_anon_budget_base() noexcept {
    const char* e = ::aura::config::raw(::aura::config::Key::AURA_SYNC_REMOUNT_PURE_ANON_BUDGET);
    if (e && *e) {
        const std::string s(e);
        if (s == "0" || s == "off" || s == "false" || s == "Off" || s == "OFF")
            return 0;
        try {
            return static_cast<std::uint64_t>(std::stoull(s));
        } catch (const std::invalid_argument&) {
            return 0;
        } catch (const std::out_of_range&) {
            return 0;
        }
    }
    return aura::compiler::typed_audit::production_defaults_active() ? 64ull : 0ull;
}
// Issue #2893: adaptive pressure + current-budget state. Pressure bp is
// 0-10000, updated after each pure-anon walk: skip pressure raises it
// (proportional to skipped slots over the budget), full-ok walks decay it
// (low pressure → budget returns toward base). deopt-window pressure
// (HotUpdateRegistry, read-only) also feeds the signal via
// aura_pure_anon_observe_deopt_window().
static std::atomic<std::uint64_t> g_pure_anon_pressure_bp{0};
static std::atomic<std::uint64_t> g_pure_anon_budget_current{0};
// Issue #2850: pure-anon budget default. Default 64 under production
// defaults (bounded first-call tax close); 0 under Soft / sandbox=off /
// tests (preserve #2637/#2666 Soft). Env AURA_SYNC_REMOUNT_PURE_ANON_BUDGET
// overrides (0 = off / today's pure-anon touch-time policy).
// Issue #2893: when the env override is UNSET, the budget becomes adaptive
// under production — base 64 scaled by recent pure-anon skip pressure up to
// a ceiling (256), so sustained agent/EDSL denseness closes more of the
// residual first-call native-hole window without unbounded work. Soft /
// budget=0 remains zero-cost. Env exact value still forces fixed.
extern "C" std::uint64_t aura_sync_remount_pure_anon_budget_default() {
    // Env override wins (exact value forces fixed — AC2 no adaptation).
    const char* e = ::aura::config::raw(::aura::config::Key::AURA_SYNC_REMOUNT_PURE_ANON_BUDGET);
    if (e && *e) {
        const std::string s(e);
        if (s == "0" || s == "off" || s == "false" || s == "Off" || s == "OFF")
            return 0;
        try {
            return static_cast<std::uint64_t>(std::stoull(s));
        } catch (const std::invalid_argument&) {
            return 0;
        } catch (const std::out_of_range&) {
            return 0;
        }
    }
    // Env unset: Soft / sandbox / tests → 0 (zero-cost, #2637/#2666).
    if (!aura::compiler::typed_audit::production_defaults_active())
        return 0;
    // Adaptive (production, env unset): base 64 scaled by pressure to
    // ceiling 256. Pressure bp (0-10000) is updated after each pure-anon
    // walk from skip pressure + deopt-window pressure (Issue #2893).
    constexpr std::uint64_t kPureAnonBudgetBase = 64;
    constexpr std::uint64_t kPureAnonBudgetCeiling = 256;
    const std::uint64_t pressure_bp = g_pure_anon_pressure_bp.load(std::memory_order_relaxed);
    const std::uint64_t headroom = kPureAnonBudgetCeiling - kPureAnonBudgetBase;
    const std::uint64_t budget = kPureAnonBudgetBase + (headroom * pressure_bp) / 10000u;
    g_pure_anon_budget_current.store(budget, std::memory_order_relaxed);
    return budget;
}
// Called after each pure-anon walk. ok = remounted within budget, skip =
// pure-anon slots past budget (still on touch-time MustDeopt policy).
// Raises pressure when skip > 0 (more headroom next reemit); decays when
// the walk was fully satisfied (all pure-anon remounted, no skip).
extern "C" void aura_pure_anon_note_walk_outcome(std::uint64_t ok, std::uint64_t skip) noexcept {
    const std::uint64_t cur = g_pure_anon_pressure_bp.load(std::memory_order_relaxed);
    if (skip > 0) {
        // Each skipped slot adds pressure; cap at 10000.
        const std::uint64_t inc = skip > ::aura::scale::kHundred ? 10000u : skip * 100u;
        const std::uint64_t next = cur > 10000u - inc ? 10000u : cur + inc;
        g_pure_anon_pressure_bp.store(next, std::memory_order_relaxed);
    } else if (ok > 0) {
        // Fully satisfied walk: decay pressure (budget drifts back to base).
        const std::uint64_t next = cur / 2;
        g_pure_anon_pressure_bp.store(next, std::memory_order_relaxed);
    }
    // ok == 0 && skip == 0 (quiet / empty) → pressure unchanged.
}
// Issue #2893: deopt-window pressure input (read-only, from
// HotUpdateRegistry). Bumps pressure bp when the window count is high.
extern "C" void aura_pure_anon_observe_deopt_window(std::uint64_t deopt_window_count) noexcept {
    if (deopt_window_count == 0)
        return;
    const std::uint64_t cur = g_pure_anon_pressure_bp.load(std::memory_order_relaxed);
    // Saturating add: each deopt in the window adds ~100 bp up to 10000.
    const std::uint64_t inc =
        deopt_window_count > ::aura::scale::kHundred ? 10000u : deopt_window_count * 100u;
    const std::uint64_t next = cur > 10000u - inc ? 10000u : cur + inc;
    g_pure_anon_pressure_bp.store(next, std::memory_order_relaxed);
}
// Issue #2893: current adaptive budget (query surface key).
extern "C" std::uint64_t aura_sync_remount_pure_anon_budget_current() noexcept {
    return g_pure_anon_budget_current.load(std::memory_order_relaxed);
}
// Issue #2893: current pressure signal 0-10000 (query surface key).
extern "C" std::uint64_t aura_pure_anon_pressure_bp() noexcept {
    return g_pure_anon_pressure_bp.load(std::memory_order_relaxed);
}
// Issue #2850: bounded pure-anon sync remount on reemit success
// (sid==0 && !has env/linear). Closes residual first-call MustDeopt
// epoch lag after reemit for short pure-anon hot sites without the
// unbounded full-anon walk. Cheaper correct option for pure anon:
// remount_or_force_deopt (capture remount is a no-op for empty
// captures; clears epoch-lag MustDeopt on success). Budget caps
// work; pure_anon_skip_budget counts pure-anon slots past the budget.
// Named (#2602) + captured (#2691) filter opposite sets — no double
// remount (sid!=0 skipped; has captures skipped). Soft / budget=0 →
// zero extra work (call site gates before this).
// Issue #2950: budget-exhausted pure-anon slots are enqueued for a
// bounded background remount drained on BoundaryExit / pipeline
// amortized path (never steal-complete #2715). Cap = budget ceiling.
//
// Issue #3277: forward decl — production pressure force-leave for
// skipped pure-anon (defined below in the #2950 bg queue section).
// Called from this walk when skip > 0 under production to close the
// no-boundary first-call window (heal without awaiting BoundaryExit).
static void pure_anon_pressure_force_leave_oldest(std::size_t max_n) noexcept;
extern "C" void aura_sync_remount_pure_anon_live_closures(std::uint64_t budget,
                                                          std::uint64_t* ok_count,
                                                          std::uint64_t* skip_budget_count) {
    std::uint64_t ok = 0;
    std::uint64_t skip = 0;
    // Deferred enqueue list (filled under table lock; enqueued after unlock
    // so bg queue mutex never nests under g_closure_table_mtx).
    std::int64_t pending_bg[256];
    std::size_t pending_n = 0;
    if (budget == 0) {
        if (ok_count)
            *ok_count = 0;
        if (skip_budget_count)
            *skip_budget_count = 0;
        return; // zero-cost when budget off
    }
    {
        std::unique_lock<std::shared_mutex> tlock;
        if (!lock_closure_table_under_workspace(tlock))
            return;
        aura_lock_workspace_write();
        const std::size_t nslots = g_closure_func_ids.size();
        if (nslots == 0) {
            aura_unlock_workspace_write();
            if (ok_count)
                *ok_count = 0;
            if (skip_budget_count)
                *skip_budget_count = 0;
            return; // AC4: quiet reemit — zero extra walk
        }
        if (g_closure_stable_func_ids.size() < nslots)
            g_closure_stable_func_ids.resize(nslots, 0);
        if (g_closure_must_deopt.size() < nslots)
            g_closure_must_deopt.resize(nslots, 0);
        const std::uint64_t live_env = aura_get_aot_live_env_frame_version();
        const std::uint64_t table_epoch = aura_aot_func_table_epoch();
        // Issue #4075: budgeted pure-anon walk uses the same live fingerprint.
        const auto linear_fp = aura_get_aot_live_linear_state_fingerprint();
        std::uint64_t used = 0;
        for (std::size_t cid = 0; cid < nslots; ++cid) {
            if (cid < g_closure_freed.size() && g_closure_freed[cid] != 0)
                continue;
            // Pure-anon only: sid==0 && no env/linear captures.
            // Opposite of named (sid!=0) and captured (sid==0 && has captures).
            const std::uint32_t sid = g_closure_stable_func_ids[cid];
            if (sid != 0)
                continue;
            if (aura_closure_has_env_or_linear_captures_unlocked(static_cast<std::int64_t>(cid)))
                continue;
            if (used >= budget) {
                ++skip;
                // Issue #2950: enqueue for background remount (cap 256).
                if (pending_n < ::aura::scale::kTwoHundredFiftySix)
                    pending_bg[pending_n++] = static_cast<std::int64_t>(cid);
                // Issue #3478 / #3851: budget skip is not overflow (do not
                // call overflow helper / bump overflow counters — #3024).
                // Production stamps MustDeopt + poisons bridge_epoch AND
                // arms the #3323 sticky overflow fence + cache invalidate
                // so MustDeopt consumption cannot open a second-call
                // soft-migrate wash onto pre-reemit native. Soft: enqueue
                // only — zero extra stores. Unnamed: no batch_deopt_for.
                // Sticky clears only on remount heal dual-fresh green
                // (same SSOT as overflow — note_capture_remount_ok).
                if (aura::compiler::typed_audit::production_defaults_active()) {
                    g_closure_must_deopt[cid] = 1;
                    if (g_closure_bridge_epochs.size() <= cid)
                        g_closure_bridge_epochs.resize(nslots, 0);
                    g_closure_bridge_epochs[cid] = 0;
                    // Issue #3851: reuse overflow sticky fence SSOT (#3323).
                    if (g_closure_pure_anon_overflow_armed.size() <= cid)
                        g_closure_pure_anon_overflow_armed.resize(nslots, 0);
                    g_closure_pure_anon_overflow_armed[cid] = 1;
                    invalidate_closure_cache_for(static_cast<std::int64_t>(cid));
                }
                continue;
            }
            // remount_or_force_deopt: for pure anon capture remount is a
            // no-op; success clears epoch-lag MustDeopt before first call.
            if (remount_or_force_deopt_unlocked_no_call_time_counter(
                    static_cast<std::int64_t>(cid), live_env, linear_fp, table_epoch) != 0)
                ++ok;
            // fail path sets MustDeopt inside remount helper — still counts
            // as a budget unit (we attempted remount).
            ++used;
        }
        aura_unlock_workspace_write();
    }
    // Issue #2950: enqueue budget-exhausted pure-anon after table unlock.
    for (std::size_t i = 0; i < pending_n; ++i)
        aura_pure_anon_bg_enqueue(pending_bg[i]);
    // Issue #3277: close the no-boundary first-call hole. Under production
    // high-frequency self-mod WITHOUT an outermost MutationBoundary
    // success-exit, skipped pure-anon (past budget) would otherwise stay on
    // touch-time MustDeopt only until BoundaryExit / residual tick heals —
    // the first post-reemit native call can still pay MustDeopt jitter.
    // Force leave-native on the oldest pending/skipped slots now (bounded
    // batch — the helper clamps to kPureAnonPressureForceBatch internally,
    // reuse #3060 pressure helper + #3024 overflow semantics) so the next
    // native call cannot execute stale code without MustDeopt / dual-fresh
    // miss. Queue stays so a later quiet drain can remount-heal.
    // Soft / Off / budget=0: never reaches here (walk gated on budget>0 and
    // production defaults only) — zero extra work (AC3).
    if (skip > 0 && aura::compiler::typed_audit::production_defaults_active())
        pure_anon_pressure_force_leave_oldest(skip);
    aura_bump_live_closure_sync_remount_pure_anon_totals(ok, skip);
    // Issue #2893: feed this walk's outcome into the adaptive pressure
    // signal (skip > 0 raises pressure → next reemit budget expands toward
    // the ceiling; fully-satisfied walk decays pressure → budget drifts
    // back to base). Quiet/empty walk (ok==0 && skip==0) leaves pressure
    // unchanged (zero extra work).
    aura_pure_anon_note_walk_outcome(ok, skip);
    if (ok_count)
        *ok_count = ok;
    if (skip_budget_count)
        *skip_budget_count = skip;
}
// ── Issue #2950: pure-anon background remount queue ──────────────
// Bounded ring (cap 256 = #2893 budget ceiling). Enqueue on budget-
// exhausted pure-anon slots during reemit-success walk; drain on
// outermost MutationBoundary success exit and reemit pipeline
// amortized path. Never steal-complete (#2715). Soft / budget=0 never
// walks → no enqueue. Empty queue drain = one relaxed size load.
static constexpr std::size_t kPureAnonBgQueueCap = 256;
static std::mutex g_pure_anon_bg_mtx;
static std::int64_t g_pure_anon_bg_q[kPureAnonBgQueueCap];
static std::size_t g_pure_anon_bg_head = 0;
static std::size_t g_pure_anon_bg_tail = 0;
static std::atomic<std::size_t> g_pure_anon_bg_size{0};
static std::atomic<std::uint64_t> g_pure_anon_bg_enqueue_total{0};
static std::atomic<std::uint64_t> g_pure_anon_bg_drain_ok_total{0};
static std::atomic<std::uint64_t> g_pure_anon_bg_drain_fail_total{0};
static std::atomic<std::uint64_t> g_pure_anon_bg_overflow_total{0};
// Issue #3024: production overflow that forced MustDeopt (leave native).
// Issue #3060: same counter reused for pressure force-leave (no new keys).
static std::atomic<std::uint64_t> g_pure_anon_bg_overflow_must_deopt_total{0};
// Issue #3323: process-wide overflow generation. Bumped (release) after
// MustDeopt + epoch poison so a call prologue that already sampled the
// pre-poison per-closure epoch can observe leave-native with one extra
// acquire load. Soft never bumps (helper is production-gated). Not a
// public query key.
static std::atomic<std::uint64_t> g_pure_anon_overflow_epoch{0};
// Issue #3060: consecutive residual budget_skip streak (production only).
static std::atomic<std::uint32_t> g_residual_budget_skip_streak{0};
static constexpr std::size_t kPureAnonPressurePendingThresh = 32;
static constexpr std::uint32_t kPureAnonBudgetSkipStreakForce = 3;
static constexpr std::size_t kPureAnonPressureForceBatch = 8;
extern "C" std::uint64_t aura_pure_anon_bg_pending() noexcept {
    return static_cast<std::uint64_t>(g_pure_anon_bg_size.load(std::memory_order_relaxed));
}
extern "C" std::uint64_t aura_pure_anon_bg_enqueue_total_v_read() noexcept {
    return g_pure_anon_bg_enqueue_total.load(std::memory_order_relaxed);
}
extern "C" std::uint64_t aura_pure_anon_bg_drain_ok_total_v_read() noexcept {
    return g_pure_anon_bg_drain_ok_total.load(std::memory_order_relaxed);
}
extern "C" std::uint64_t aura_pure_anon_bg_drain_fail_total_v_read() noexcept {
    return g_pure_anon_bg_drain_fail_total.load(std::memory_order_relaxed);
}
extern "C" std::uint64_t aura_pure_anon_bg_overflow_total_v_read() noexcept {
    return g_pure_anon_bg_overflow_total.load(std::memory_order_relaxed);
}
extern "C" std::uint64_t aura_pure_anon_bg_overflow_must_deopt_total_v_read() noexcept {
    return g_pure_anon_bg_overflow_must_deopt_total.load(std::memory_order_relaxed);
}
static std::atomic<std::uint64_t> g_pure_anon_heal_last_overflow{0};
static std::atomic<std::uint32_t> g_pure_anon_fail_exit_age{0};
static constexpr std::uint32_t kPureAnonHealFailExitStride = 8;
extern "C" void aura_test_reset_pure_anon_bg_queue() noexcept {
    std::scoped_lock lock(g_pure_anon_bg_mtx);
    g_pure_anon_bg_head = 0;
    g_pure_anon_bg_tail = 0;
    g_pure_anon_bg_size.store(0, std::memory_order_relaxed);
    // Totals stay monotonic (Agents delta); do not zero.
    // Issue #3342: snapshot overflow so the next overflow-advanced heal
    // is relative to this reset, not process lifetime.
    g_pure_anon_heal_last_overflow.store(
        g_pure_anon_bg_overflow_total.load(std::memory_order_relaxed), std::memory_order_relaxed);
    g_pure_anon_fail_exit_age.store(0, std::memory_order_relaxed);
}
// Issue #3024 / #3060: production fail-closed leave-native. Set MustDeopt
// + poison bridge_epoch so dual-fresh / call leave native immediately.
// Residual remount (#2928) restamps on heal — not a second closure table.
// Caller must NOT hold g_pure_anon_bg_mtx (queue → table is unused elsewhere).
// Issue #3323: also drop the inline cache, publish a release fence, and
// bump g_pure_anon_overflow_epoch so a concurrent call that already
// sampled the pre-poison epoch still observes MustDeopt / dual-fresh
// fail before native dispatch. Soft never calls this helper.
static void pure_anon_bg_overflow_force_leave_native(std::int64_t closure_id) noexcept {
    if (closure_id < 0)
        return;
    std::unique_lock<std::shared_mutex> lock(g_closure_table_mtx);
    const auto cid = static_cast<std::size_t>(closure_id);
    if (cid >= g_closure_func_ids.size())
        return;
    if (cid < g_closure_freed.size() && g_closure_freed[cid] != 0)
        return;
    if (g_closure_must_deopt.size() <= cid)
        g_closure_must_deopt.resize(g_closure_func_ids.size(), 0);
    g_closure_must_deopt[cid] = 1;
    if (g_closure_bridge_epochs.size() <= cid)
        g_closure_bridge_epochs.resize(g_closure_func_ids.size(), 0);
    g_closure_bridge_epochs[cid] = 0;
    // Issue #3323: arm the sticky fence — survives MustDeopt consumption
    // by a concurrent caller (#2128 force-deopt) until remount heal.
    if (g_closure_pure_anon_overflow_armed.size() <= cid)
        g_closure_pure_anon_overflow_armed.resize(g_closure_func_ids.size(), 0);
    g_closure_pure_anon_overflow_armed[cid] = 1;
    invalidate_closure_cache_for(closure_id);
    aura::util::thread_fence(std::memory_order_release);
    g_pure_anon_overflow_epoch.fetch_add(1, std::memory_order_release);
}
extern "C" void aura_pure_anon_bg_enqueue(std::int64_t closure_id) noexcept {
    if (closure_id < 0)
        return;
    bool overflowed = false;
    {
        std::scoped_lock lock(g_pure_anon_bg_mtx);
        const auto sz = g_pure_anon_bg_size.load(std::memory_order_relaxed);
        if (sz >= kPureAnonBgQueueCap) {
            g_pure_anon_bg_overflow_total.fetch_add(1, std::memory_order_relaxed);
            aura_bump_pure_anon_bg_totals(/*enqueue=*/0, /*drain_ok=*/0, /*drain_fail=*/0,
                                          /*overflow=*/1);
            overflowed = true;
        } else {
            g_pure_anon_bg_q[g_pure_anon_bg_tail] = closure_id;
            g_pure_anon_bg_tail = (g_pure_anon_bg_tail + 1) % kPureAnonBgQueueCap;
            g_pure_anon_bg_size.store(sz + 1, std::memory_order_relaxed);
            g_pure_anon_bg_enqueue_total.fetch_add(1, std::memory_order_relaxed);
            aura_bump_pure_anon_bg_totals(/*enqueue=*/1, /*drain_ok=*/0, /*drain_fail=*/0,
                                          /*overflow=*/0);
        }
    }
    // Issue #3024: production + overflow → MustDeopt before return.
    // Soft / sandbox=off / budget=0: overflow counter only (AC2).
    // Residual tick still heals when capacity recovers (#2928).
    if (overflowed && aura::compiler::typed_audit::production_defaults_active()) {
        pure_anon_bg_overflow_force_leave_native(closure_id);
        g_pure_anon_bg_overflow_must_deopt_total.fetch_add(1, std::memory_order_relaxed);
        aura_bump_pure_anon_bg_overflow_must_deopt_total(1);
    }
}
// Issue #3060: production pressure — peek oldest pending pure-anon and
// MustDeopt them (reuse #3024 helper). Do not pop: later quiet drain
// can remount-heal. Soft never calls this. Bounded batch, no new counter.
static void pure_anon_pressure_force_leave_oldest(std::size_t max_n) noexcept {
    if (max_n == 0)
        return;
    std::int64_t batch[kPureAnonPressureForceBatch];
    std::size_t n = 0;
    {
        std::scoped_lock lock(g_pure_anon_bg_mtx);
        auto sz = g_pure_anon_bg_size.load(std::memory_order_relaxed);
        auto head = g_pure_anon_bg_head;
        const auto lim = max_n < kPureAnonPressureForceBatch ? max_n : kPureAnonPressureForceBatch;
        while (n < lim && n < sz) {
            batch[n++] = g_pure_anon_bg_q[head];
            head = (head + 1) % kPureAnonBgQueueCap;
        }
    }
    for (std::size_t i = 0; i < n; ++i) {
        if (batch[i] < 0)
            continue;
        pure_anon_bg_overflow_force_leave_native(batch[i]);
        g_pure_anon_bg_overflow_must_deopt_total.fetch_add(1, std::memory_order_relaxed);
        aura_bump_pure_anon_bg_overflow_must_deopt_total(1);
    }
}
extern "C" void aura_pure_anon_bg_remount_drain(std::uint64_t max_n) noexcept {
    // Quiet path: empty queue → single relaxed load, no remount work.
    if (g_pure_anon_bg_size.load(std::memory_order_relaxed) == 0 || max_n == 0)
        return;
    // Pop up to max_n under queue lock, then remount under table lock
    // (never nest queue mutex under table lock the other way).
    std::int64_t batch[kPureAnonBgQueueCap];
    std::size_t n = 0;
    {
        std::scoped_lock lock(g_pure_anon_bg_mtx);
        auto sz = g_pure_anon_bg_size.load(std::memory_order_relaxed);
        while (n < max_n && sz > 0) {
            batch[n++] = g_pure_anon_bg_q[g_pure_anon_bg_head];
            g_pure_anon_bg_head = (g_pure_anon_bg_head + 1) % kPureAnonBgQueueCap;
            --sz;
        }
        g_pure_anon_bg_size.store(sz, std::memory_order_relaxed);
    }
    if (n == 0)
        return;
    std::uint64_t ok = 0;
    std::uint64_t fail = 0;
    {
        std::unique_lock<std::shared_mutex> tlock;
        if (!lock_closure_table_under_workspace(tlock))
            return;
        aura_lock_workspace_write();
        const std::uint64_t live_env = aura_get_aot_live_env_frame_version();
        const std::uint64_t table_epoch = aura_aot_func_table_epoch();
        const std::size_t nslots = g_closure_func_ids.size();
        for (std::size_t i = 0; i < n; ++i) {
            const auto cid = batch[i];
            if (cid < 0 || static_cast<std::size_t>(cid) >= nslots)
                continue;
            if (static_cast<std::size_t>(cid) < g_closure_freed.size() &&
                g_closure_freed[static_cast<std::size_t>(cid)] != 0)
                continue;
            // Pure-anon only (named/captured filters) — skip if status changed.
            if (static_cast<std::size_t>(cid) < g_closure_stable_func_ids.size() &&
                g_closure_stable_func_ids[static_cast<std::size_t>(cid)] != 0)
                continue;
            if (aura_closure_has_env_or_linear_captures_unlocked(cid))
                continue;
            // Issue #3060: remount fail uses the shared MustDeopt path
            // (remount_or_force_deopt_unlocked_no_call_time_counter).
            // Issue #4307: this drain already skipped env/linear captures
            // (aura_closure_has_env_or_linear_captures_unlocked). Keep
            // linear_fp=0; do not special-case 0 as "skip linear" elsewhere.
            if (remount_or_force_deopt_unlocked_no_call_time_counter(cid, live_env,
                                                                     /*linear_fp=*/0,
                                                                     table_epoch) != 0)
                ++ok;
            else
                ++fail;
        }
        aura_unlock_workspace_write();
    }
    if (ok)
        g_pure_anon_bg_drain_ok_total.fetch_add(ok, std::memory_order_relaxed);
    if (fail)
        g_pure_anon_bg_drain_fail_total.fetch_add(fail, std::memory_order_relaxed);
    aura_bump_pure_anon_bg_totals(/*enqueue=*/0, ok, fail, /*overflow=*/0);
    // Issue #3227: successful remount may relocate linear roots.
    // Issue #3448: last==0 green face still drops on remount.
    // Issue #3548: max_n>0 && remounted==0 strips prior green face.
    // Issue #3578: (void) is observability — counters + next owned gate
    // consume the result; not an immediate commit-barrier. Quiet=unknown.
    if (ok > 0)
        (void)aura::compiler::typed_audit::rebind_linear_proof_after_root_migration();
    else
        aura::compiler::typed_audit::strip_green_face_on_remount_last_zero();
}
// Issue #3342: production amortize heal when success BoundaryExit is
// absent (failure-dominated / boundary-sparse HF mutate). Overflow
// MustDeopt + poison stay fail-closed (#3024/#3323); this only re-arms
// residual tick + bg drain so recovery cannot starve. Soft / Off /
// budget=0: one production_defaults load then return. Never steal-complete
// (#2715). Reuses existing remount / drain counters (no new query key).
extern "C" void aura_pure_anon_maybe_heal_starved(void) noexcept {
    if (!aura::compiler::typed_audit::production_defaults_active()) {
        g_pure_anon_fail_exit_age.store(0, std::memory_order_relaxed);
        return;
    }
    const auto pending = g_pure_anon_bg_size.load(std::memory_order_relaxed);
    if (pending == 0) {
        g_pure_anon_fail_exit_age.store(0, std::memory_order_relaxed);
        return;
    }
    const auto overflow = g_pure_anon_bg_overflow_total.load(std::memory_order_relaxed);
    const auto last = g_pure_anon_heal_last_overflow.load(std::memory_order_relaxed);
    const bool overflow_advanced = overflow > last;
    const bool pressure = pending >= kPureAnonPressurePendingThresh;
    if (!overflow_advanced && !pressure)
        return;
    // Pressure-only (no overflow since last heal): rate-limit so HF reject
    // does not walk every outermost abort. Overflow-advanced heals now.
    if (!overflow_advanced) {
        const auto age = g_pure_anon_fail_exit_age.fetch_add(1, std::memory_order_relaxed) + 1;
        if (age < kPureAnonHealFailExitStride)
            return;
        g_pure_anon_fail_exit_age.store(0, std::memory_order_relaxed);
    }
    const auto b = aura_residual_remount_budget_default();
    if (b > 0)
        aura_residual_live_closure_remount_tick(b);
    const auto max_n = aura_sync_remount_pure_anon_budget_base();
    if (max_n > 0)
        aura_pure_anon_bg_remount_drain(max_n);
    g_pure_anon_heal_last_overflow.store(overflow, std::memory_order_relaxed);
}
// ── Issue #2928: budgeted residual live-closure remount (round-robin) ──
// Outside reemit-success (#2602/#2691/#2850). Amortizes residual MustDeopt
// / generation-behind when deferred reemit, Soft fuse lag, or steal
// interleaving miss the success-path sync walk.
//   - cursor + budget B (default 32 production; 0 Soft / env=0)
//   - per tick: remount_or_force_deopt up to B live slots from cursor
//   - on remount ok: clear MustDeopt + restamp bridge/defuse/env
//   - hard storm / reemit throttle → skip walk (budget_skip +1)
//   - Soft / budget=0 / nslots==0 → zero extra work beyond budget load
// Issue #2977: production + (force_jit_regions_mask | last_success) != 0
// prefers closures whose stable_func_id bit (sid % 64) intersects the
// mask, inside the same budget B. Remaining budget continues the
// global cursor so non-demoted closures rotate (no starvation). Soft /
// mask idle → identical to #2928 (no extra walk). Storm skip unchanged.
// Call sites: on_reemit_pipeline_call quiet path; MutationBoundary
// outermost success exit (after deferred drain). Never on reemit-success
// remount path (AC3 no double-remount same tick).
static std::atomic<std::uint64_t> g_residual_remount_cursor{0};
// Issue #3886: coalesce pipeline quiet tick + BoundaryExit tick in the
// same outermost exit. Same gen → skip duplicate walk (storm skip still
// inside the tick). note_boundary_exit bumps gen for the next mutate.
// Issue #4024: per-Evaluator exit gen (not process-global). Peer
// BoundaryExit must not coalesce-steal another eval's quiet/exit tick.
// Keyed by TLS readiness Evaluator* (outermost MutationBoundary). Null
// TLS → slot 0 (tests / outside-boundary quiet). Cap full → overflow
// slot (shared; dual-fresh + MustDeopt still block leave-native). Soft
// budget=0 zero walk unchanged. #3910 note-before-coalesce kept.
struct ResidualRemountExitSlot {
    std::atomic<std::uintptr_t> eval{0};
    std::atomic<std::uint64_t> exit_gen{1};
    std::atomic<std::uint64_t> ticked_gen{0};
};
static constexpr std::size_t kResidualRemountExitSlotCap = 16;
static ResidualRemountExitSlot g_residual_remount_exit_slots[kResidualRemountExitSlotCap];
// Overflow when all keyed slots are live with other evals — shared, rare.
static ResidualRemountExitSlot g_residual_remount_exit_overflow{};
static std::uintptr_t residual_remount_eval_key() noexcept {
    // Outermost MutationBoundary publishes readiness Evaluator* (#3379).
    if (auto* p = ::g_tls_audit_commit_readiness_evaluator)
        return aura::compiler::bits_from_ptr(p);
    return 0;
}
static ResidualRemountExitSlot& residual_remount_exit_slot() noexcept {
    const auto key = residual_remount_eval_key();
    // Slot 0 is reserved for null TLS (tests / outside-boundary quiet).
    if (key == 0)
        return g_residual_remount_exit_slots[0];
    int empty = -1;
    for (std::size_t i = 1; i < kResidualRemountExitSlotCap; ++i) {
        const auto cur = g_residual_remount_exit_slots[i].eval.load(std::memory_order_relaxed);
        if (cur == key)
            return g_residual_remount_exit_slots[i];
        if (cur == 0 && empty < 0)
            empty = static_cast<int>(i);
    }
    if (empty >= 0) {
        std::uintptr_t expected = 0;
        auto& s = g_residual_remount_exit_slots[static_cast<std::size_t>(empty)];
        if (s.eval.compare_exchange_strong(expected, key, std::memory_order_relaxed) ||
            expected == key)
            return s;
        for (std::size_t i = 1; i < kResidualRemountExitSlotCap; ++i) {
            if (g_residual_remount_exit_slots[i].eval.load(std::memory_order_relaxed) == key)
                return g_residual_remount_exit_slots[i];
        }
    }
    // Cap full of other evals — do not steal a peer slot (#4024 residual).
    return g_residual_remount_exit_overflow;
}
// Process-local totals (light-link-safe; metrics bump may be weak stub).
static std::atomic<std::uint64_t> g_residual_remount_ok_total{0};
static std::atomic<std::uint64_t> g_residual_remount_budget_skip_total{0};
// Issue #2977: prefer-path enter (ticks that took the coverage queue)
// and hit (remount ok on a preferred cid). Soft / idle never bump.
static std::atomic<std::uint64_t> g_residual_remount_prefer_force_jit_total{0};
static std::atomic<std::uint64_t> g_residual_remount_prefer_hit_total{0};
// Test override: when set (non-UINT64_MAX), budget_default returns it.
static std::atomic<std::uint64_t> g_residual_remount_budget_override{UINT64_MAX};
// Test: force storm/throttle skip path without spinning deopt storm.
static std::atomic<std::uint8_t> g_residual_force_skip{0};
// Issue #4025: quiet-window residual remount nudge. Armed when heal clears
// define-active (#3976 idle hole); consumed when a residual tick walks past
// the storm gate. Soft Global budget_skip keeps the nudge armed.
static std::atomic<std::uint8_t> g_residual_remount_quiet_nudge{0};
extern "C" std::uint64_t aura_residual_remount_budget_default() noexcept {
    const auto ov = g_residual_remount_budget_override.load(std::memory_order_relaxed);
    if (ov != UINT64_MAX)
        return ov;
    const char* e = ::aura::config::raw(::aura::config::Key::AURA_RESIDUAL_REMOUNT_BUDGET);
    if (e && *e) {
        std::uint64_t v = 0;
        for (const char* p = e; *p >= '0' && *p <= '9'; ++p)
            v = v * 10 + static_cast<std::uint64_t>(*p - '0');
        return v; // explicit 0 = off
    }
    // Soft / sandbox / tests → 0 (zero walk); production Restricted → 32.
    return aura::compiler::typed_audit::production_defaults_active() ? 32ull : 0ull;
}
extern "C" std::uint64_t aura_residual_remount_cursor() noexcept {
    return g_residual_remount_cursor.load(std::memory_order_relaxed);
}
extern "C" std::uint64_t aura_residual_remount_ok_total_v_read() noexcept {
    return g_residual_remount_ok_total.load(std::memory_order_relaxed);
}
extern "C" std::uint64_t aura_residual_remount_budget_skip_total_v_read() noexcept {
    return g_residual_remount_budget_skip_total.load(std::memory_order_relaxed);
}
extern "C" std::uint64_t aura_residual_remount_prefer_force_jit_total_v_read() noexcept {
    return g_residual_remount_prefer_force_jit_total.load(std::memory_order_relaxed);
}
extern "C" std::uint64_t aura_residual_remount_prefer_hit_total_v_read() noexcept {
    return g_residual_remount_prefer_hit_total.load(std::memory_order_relaxed);
}
extern "C" void aura_test_set_residual_remount_budget(std::uint64_t budget) noexcept {
    g_residual_remount_budget_override.store(budget, std::memory_order_relaxed);
}
extern "C" void aura_test_set_residual_remount_cursor(std::uint64_t cursor) noexcept {
    g_residual_remount_cursor.store(cursor, std::memory_order_relaxed);
}
// Issue #2977: test inject sid so light-link (stable-map stub) can still
// exercise prefer without aura_get_or_preserve_stable_func_id.
// Issue #3746: inject an unstamped table epoch so residual capture remount
// cannot wash MustDeopt while table tracking is on (dual-fresh skip).
extern "C" void aura_test_set_closure_table_epoch(std::int64_t closure_id,
                                                  std::uint64_t epoch) noexcept {
    if (closure_id < 0)
        return;
    std::unique_lock<std::shared_mutex> tlock(g_closure_table_mtx);
    const auto cid = static_cast<std::size_t>(closure_id);
    if (cid >= g_closure_func_ids.size())
        return;
    if (g_closure_table_epochs.size() <= cid)
        g_closure_table_epochs.resize(g_closure_func_ids.size(), 0);
    g_closure_table_epochs[cid] = epoch;
}
extern "C" void aura_test_set_closure_stable_func_id(std::int64_t closure_id,
                                                     std::uint32_t sid) noexcept {
    if (closure_id < 0)
        return;
    std::unique_lock<std::shared_mutex> tlock(g_closure_table_mtx);
    const auto cid = static_cast<std::size_t>(closure_id);
    if (cid >= g_closure_func_ids.size())
        return;
    if (g_closure_stable_func_ids.size() < g_closure_func_ids.size())
        g_closure_stable_func_ids.resize(g_closure_func_ids.size(), 0);
    g_closure_stable_func_ids[cid] = sid;
}
extern "C" void aura_test_set_residual_remount_force_skip(int v) noexcept {
    g_residual_force_skip.store(v != 0 ? 1 : 0, std::memory_order_relaxed);
}
extern "C" void aura_test_reset_residual_remount_state() noexcept {
    g_residual_remount_cursor.store(0, std::memory_order_relaxed);
    g_residual_remount_budget_override.store(UINT64_MAX, std::memory_order_relaxed);
    g_residual_force_skip.store(0, std::memory_order_relaxed);
    g_residual_budget_skip_streak.store(0, std::memory_order_relaxed);
    g_residual_remount_quiet_nudge.store(0, std::memory_order_relaxed);
    for (std::size_t i = 0; i < kResidualRemountExitSlotCap; ++i) {
        g_residual_remount_exit_slots[i].eval.store(0, std::memory_order_relaxed);
        g_residual_remount_exit_slots[i].exit_gen.store(1, std::memory_order_relaxed);
        g_residual_remount_exit_slots[i].ticked_gen.store(0, std::memory_order_relaxed);
    }
    g_residual_remount_exit_overflow.eval.store(0, std::memory_order_relaxed);
    g_residual_remount_exit_overflow.exit_gen.store(1, std::memory_order_relaxed);
    g_residual_remount_exit_overflow.ticked_gen.store(0, std::memory_order_relaxed);
    // Do not zero ok/skip totals — monotonic for Agents; tests delta against snapshot.
}
// Issue #3886 / #4024: at most one residual remount walk per outermost
// exit per Evaluator. Returns 1 if this call ran (or would run) the
// tick; 0 if duplicate for this eval's current exit gen.
extern "C" int aura_residual_remount_tick_coalesce(std::uint64_t budget) {
    auto& slot = residual_remount_exit_slot();
    const auto gen = slot.exit_gen.load(std::memory_order_relaxed);
    // Issue #4025: quiet-window nudge bypasses same-exit coalesce skip so a
    // heal-cleared define-active leftover still gets one residual walk.
    const bool nudged = g_residual_remount_quiet_nudge.load(std::memory_order_relaxed) != 0;
    if (!nudged && slot.ticked_gen.load(std::memory_order_relaxed) == gen)
        return 0;
    aura_residual_live_closure_remount_tick(budget);
    slot.ticked_gen.store(gen, std::memory_order_relaxed);
    return 1;
}
// Issue #4025: arm quiet residual remount nudge (heal cleared define-active).
// Does not walk here — Soft Global / throttle still budget_skip inside the
// tick; the next quiet residual coalesce / tick consumes the nudge.
extern "C" void aura_residual_remount_quiet_nudge() noexcept {
    g_residual_remount_quiet_nudge.store(1, std::memory_order_relaxed);
}
extern "C" int aura_residual_remount_quiet_nudge_pending() noexcept {
    return g_residual_remount_quiet_nudge.load(std::memory_order_relaxed) != 0 ? 1 : 0;
}
// Issue #3910 / #4024: bump this eval's exit gen (peer gens untouched).
extern "C" void aura_residual_remount_note_boundary_exit() {
    residual_remount_exit_slot().exit_gen.fetch_add(1, std::memory_order_relaxed);
}
// Issue #3607: the sid%64 "region bit" helper is gone. force_jit_regions_mask
// and last_reemit_success_region_mask are #3445 reason-group words (bits 0-4
// via aot_reload_fail_to_force_jit_mask); ANDing them against 1<<(sid%64)
// healed an accidental sid-modulo set instead of the defines that actually
// re-emitted (sid%64 was neither necessary nor sufficient). Per-closure
// coverage is the #3229 define side set (relower_success_covers_define).
// Residual prefer: idle side set → no prefer pass; FIFO like pre-#2977
// (budget still caps — the full named FIFO residual tick). Issue #3976:
// covered remount does NOT treat idle as "every named sid is covered";
// skip that walk; this residual tick + call-time MustDeopt own leftover.
extern "C" void aura_residual_live_closure_remount_tick(std::uint64_t budget) {
    // AC4: budget=0 → zero walk (caller may still have done one relaxed load).
    if (budget == 0) {
        g_residual_budget_skip_streak.store(0, std::memory_order_relaxed);
        return;
    }
    // AC2: hard storm / health throttle → skip remount storm.
    // storm_level >= 2 = Global or Both; should_throttle covers deopt hard window.
    // Test force-skip injects the same branch without spinning deopt storm.
    const auto storm = static_cast<std::uint64_t>(aura_hot_update_current_storm_level());
    if (g_residual_force_skip.load(std::memory_order_relaxed) != 0 || storm >= 2 ||
        aura_hot_update_should_throttle_reemit() != 0) {
        g_residual_remount_budget_skip_total.fetch_add(1, std::memory_order_relaxed);
        aura_bump_residual_remount_totals(/*ok=*/0, /*budget_skip=*/1);
        // Issue #3060: production + repeated budget_skip (or pending past
        // the soft threshold) force-leaves oldest pending pure-anon via
        // the #3024 helper. Soft / Off: skip counter only. Queue stays
        // so a later quiet drain can remount-heal.
        if (aura::compiler::typed_audit::production_defaults_active()) {
            const auto streak =
                g_residual_budget_skip_streak.fetch_add(1, std::memory_order_relaxed) + 1;
            const auto pending = g_pure_anon_bg_size.load(std::memory_order_relaxed);
            if (pending > 0 && (pending >= kPureAnonPressurePendingThresh ||
                                streak >= kPureAnonBudgetSkipStreakForce))
                pure_anon_pressure_force_leave_oldest(kPureAnonPressureForceBatch);
        } else {
            g_residual_budget_skip_streak.store(0, std::memory_order_relaxed);
        }
        // Issue #4029: storm/throttle/force-skip still remounted==0 this tick —
        // align #3548 face hygiene (Soft/Off strip remains no-op).
        if (aura::compiler::typed_audit::production_defaults_active())
            aura::compiler::typed_audit::strip_green_face_on_remount_last_zero();
        return;
    }
    g_residual_budget_skip_streak.store(0, std::memory_order_relaxed);
    // Issue #4025: quiet nudge consumed once the tick is past storm/throttle
    // (a real walk attempt). Soft Global budget_skip above leaves it armed.
    g_residual_remount_quiet_nudge.store(0, std::memory_order_relaxed);
    std::uint64_t ok = 0;
    std::uint64_t prefer_hit = 0;
    bool prefer_entered = false;
    {
        // Issue #5991: a MutationBoundaryGuard exit holds workspace_mtx_
        // (Workspace rank) and drives remount under it. Waiting here for
        // g_closure_table_mtx (Closures rank) inverts the canonical
        // Workspace -> Closures order against JIT runtime paths that hold
        // the closure table and take workspace (ABBA deadlock). Remount is
        // opportunistic: under an existing Workspace hold, try_lock the
        // table and skip this tick on contention; later ticks heal.
        std::unique_lock<std::shared_mutex> tlock(g_closure_table_mtx, std::defer_lock);
        if (aura::compiler::lock_order::is_held(aura::compiler::lock_order::Level::Workspace)) {
            if (!tlock.try_lock()) {
                g_residual_remount_budget_skip_total.fetch_add(1, std::memory_order_relaxed);
                aura_bump_residual_remount_totals(/*ok=*/0, /*budget_skip=*/1);
                return;
            }
        } else {
            tlock.lock();
        }
        aura_lock_workspace_write();
        const std::size_t nslots = g_closure_func_ids.size();
        if (nslots == 0) {
            aura_unlock_workspace_write();
            // Issue #3548: budget>0 && remounted==0 (empty table) still
            // strips prior green face after the lock block.
        } else {
            if (g_closure_must_deopt.size() < nslots)
                g_closure_must_deopt.resize(nslots, 0);
            if (g_closure_bridge_epochs.size() < nslots)
                g_closure_bridge_epochs.resize(nslots, 0);
            if (g_closure_defuse_versions.size() < nslots)
                g_closure_defuse_versions.resize(nslots, 0);
            if (g_closure_env_gen.size() < nslots)
                g_closure_env_gen.resize(nslots, 0);
            if (g_closure_stable_func_ids.size() < nslots)
                g_closure_stable_func_ids.resize(nslots, 0);
            const std::uint64_t live_env = aura_get_aot_live_env_frame_version();
            const std::uint64_t table_epoch = aura_aot_func_table_epoch();
            // Issue #4307: same fingerprint as the #4075 named walk.
            // Passing 0 fails every non-zero g_closure_linear_state.
            const auto linear_fp = aura_get_aot_live_linear_state_fingerprint();
            const std::uint64_t start =
                g_residual_remount_cursor.load(std::memory_order_relaxed) % nslots;
            // Issue #2977: production + non-idle coverage → prefer queue.
            // Soft / idle → prefer_mask=0, identical to #2928 (no extra walk).
            // Issue #3607: force | last_success is the cheap "something
            // happened" gate, but those words are #3445 reason-group bits —
            // NOT sid bitmaps. The prefer set is the #3229 define side set
            // (defines that actually re-emitted). Side set idle → no prefer
            // pass; FIFO like pre-#2977 (budget still caps).
            std::uint64_t prefer_mask = 0;
            bool prefer_define = false;
            if (aura::compiler::typed_audit::production_defaults_active()) {
                prefer_mask = aura_hot_update_force_jit_regions_mask() |
                              aura_hot_update_last_reemit_success_region_mask();
                if (prefer_mask != 0 && aura_hot_update_relower_success_define_active() != 0)
                    prefer_define = true;
            }
            auto heal_slot = [&](std::size_t cid) -> bool {
                if (remount_or_force_deopt_unlocked_no_call_time_counter(
                        static_cast<std::int64_t>(cid), live_env, linear_fp, table_epoch) != 0) {
                    // Issue #3503: env_gen only; MustDeopt stays if dual-fresh miss.
                    note_capture_remount_ok_keep_epochs_unlocked(cid, live_env);
                    ++ok;
                    return true;
                }
                return false;
            };
            std::uint64_t used = 0;
            std::size_t steps = 0;
            std::size_t idx = static_cast<std::size_t>(start);
            if (prefer_define) {
                prefer_entered = true;
                std::size_t pidx = static_cast<std::size_t>(start);
                std::size_t psteps = 0;
                while (used < budget && psteps < nslots) {
                    const std::size_t cid = pidx;
                    pidx = (pidx + 1) % nslots;
                    ++psteps;
                    if (cid < g_closure_freed.size() && g_closure_freed[cid] != 0)
                        continue;
                    // Issue #3229 / #3607: prefer exactly the defines that
                    // re-emitted. Anon (sid==0) and unrecorded ids stay on
                    // the FIFO pass (fail-close: unrecorded id stays residual).
                    if (cid >= g_closure_stable_func_ids.size())
                        continue;
                    const auto sid = g_closure_stable_func_ids[cid];
                    if (sid == 0 || aura_hot_update_relower_success_covers_define(sid) == 0)
                        continue;
                    if (heal_slot(cid))
                        ++prefer_hit;
                    ++used;
                }
            }
            while (used < budget && steps < nslots) {
                const std::size_t cid = idx;
                idx = (idx + 1) % nslots;
                ++steps;
                if (cid < g_closure_freed.size() && g_closure_freed[cid] != 0)
                    continue;
                // Already considered on the prefer pass — no double remount.
                // Issue #3607: the prefer set is the #3229 define side set,
                // not a sid-modulo intersection; unrecorded named slots fall
                // through to this FIFO pass as usual.
                if (prefer_define && cid < g_closure_stable_func_ids.size()) {
                    const auto sid = g_closure_stable_func_ids[cid];
                    if (sid != 0 && aura_hot_update_relower_success_covers_define(sid) != 0)
                        continue;
                }
                (void)heal_slot(cid);
                ++used;
            }
            // AC4: always rotate the global cursor. If prefer spent the
            // whole budget, still advance so non-demoted slots are not starved.
            if (steps == 0 && nslots != 0) {
                const auto adv = static_cast<std::size_t>(
                    budget < static_cast<std::uint64_t>(nslots) ? budget : nslots);
                idx = (static_cast<std::size_t>(start) + adv) % nslots;
            }
            g_residual_remount_cursor.store(static_cast<std::uint64_t>(idx),
                                            std::memory_order_relaxed);
            aura_unlock_workspace_write();
        } // nslots != 0
    }
    if (prefer_entered) {
        g_residual_remount_prefer_force_jit_total.fetch_add(1, std::memory_order_relaxed);
        if (prefer_hit > 0)
            g_residual_remount_prefer_hit_total.fetch_add(prefer_hit, std::memory_order_relaxed);
        aura_bump_residual_remount_prefer_totals(1, prefer_hit);
    }
    if (ok > 0) {
        g_residual_remount_ok_total.fetch_add(ok, std::memory_order_relaxed);
        aura_bump_residual_remount_totals(ok, /*budget_skip=*/0);
        // Issue #3227: remount changed live linear roots — rebind/reject.
        // Issue #3448: last==0 green face still drops.
        // Issue #3578: (void) is observability — counters + next owned gate
        // consume the result; not an immediate commit-barrier. Quiet=unknown.
        (void)aura::compiler::typed_audit::rebind_linear_proof_after_root_migration();
    } else {
        // Issue #3548: budget>0 && remounted==0 (incl. nslots==0) strips
        // prior last_proof_stamper_bound so the next mutate is not green.
        aura::compiler::typed_audit::strip_green_face_on_remount_last_zero();
    }
}
// ── Issue #2978: reemit-success sync covered-named remount ──
// After a clean reemit success, remount named (sid != 0) closures the
// success covered. Issue #3607: last_reemit_success is a #3445
// reason-group word — it gates the walk (mask != 0), it is NOT a sid
// bitmap. Per-closure coverage is the #3229 define side set. Issue
// #3976: idle side set skips this walk (do not treat every named sid
// as covered); residual tick + call-time MustDeopt own leftover.
// Budget-exempt vs residual (#2928); cap N so a huge named table
// cannot stall the pipeline. Overflow stays MustDeopt and residual
// still rotates them (AC4). Anonymous / pure-anon stay on residual
// / #2950 (AC3). Issue #3060 does not promote sid==0 into this walk.
// Soft / mask==0 / cap==0 / define-idle → zero walk (AC2 / #3976).
// On remount ok: clear MustDeopt + restamp (same heal as #2928)
// so the next call does not force-deopt.
static std::atomic<std::uint64_t> g_reemit_success_sync_covered_ok_total{0};
static std::atomic<std::uint64_t> g_reemit_success_sync_covered_fail_total{0};
static std::atomic<std::uint64_t> g_reemit_success_sync_covered_cap_hit_total{0};
// Issue #3785: Soft Global storm / reemit throttle → sync covered remount
// budget_skip (same face as residual remount tick).
static std::atomic<std::uint64_t> g_reemit_success_sync_covered_budget_skip_total{0};
static std::atomic<std::uint64_t> g_reemit_success_sync_covered_cap_override{UINT64_MAX};
extern "C" std::uint64_t aura_reemit_success_sync_covered_cap_default() noexcept {
    const auto ov = g_reemit_success_sync_covered_cap_override.load(std::memory_order_relaxed);
    if (ov != UINT64_MAX)
        return ov;
    const char* e = ::aura::config::raw(::aura::config::Key::AURA_REEMIT_SUCCESS_SYNC_COVERED_CAP);
    if (e && *e) {
        std::uint64_t v = 0;
        for (const char* p = e; *p >= '0' && *p <= '9'; ++p)
            v = v * 10 + static_cast<std::uint64_t>(*p - '0');
        return v; // explicit 0 = off
    }
    // Soft / sandbox / tests → 0; production slightly above residual 32.
    return aura::compiler::typed_audit::production_defaults_active() ? 64ull : 0ull;
}
extern "C" std::uint64_t aura_reemit_success_sync_covered_ok_total_v_read() noexcept {
    return g_reemit_success_sync_covered_ok_total.load(std::memory_order_relaxed);
}
extern "C" std::uint64_t aura_reemit_success_sync_covered_fail_total_v_read() noexcept {
    return g_reemit_success_sync_covered_fail_total.load(std::memory_order_relaxed);
}
extern "C" std::uint64_t aura_reemit_success_sync_covered_cap_hit_total_v_read() noexcept {
    return g_reemit_success_sync_covered_cap_hit_total.load(std::memory_order_relaxed);
}
extern "C" std::uint64_t aura_reemit_success_sync_covered_budget_skip_total_v_read() noexcept {
    return g_reemit_success_sync_covered_budget_skip_total.load(std::memory_order_relaxed);
}
// Issue #3812: registry Soft Global default-deny path counts budget_skip
// without entering the named FIFO walk.
extern "C" void aura_note_reemit_success_sync_covered_budget_skip() noexcept {
    g_reemit_success_sync_covered_budget_skip_total.fetch_add(1, std::memory_order_relaxed);
}
extern "C" void aura_test_set_reemit_success_sync_covered_cap(std::uint64_t cap) noexcept {
    g_reemit_success_sync_covered_cap_override.store(cap, std::memory_order_relaxed);
}
extern "C" void aura_test_reset_reemit_success_sync_covered_state() noexcept {
    g_reemit_success_sync_covered_cap_override.store(UINT64_MAX, std::memory_order_relaxed);
}
// Issue #3812: Soft Global critical-bypass remount allow (default deny).
// Requires !hard && policy && armed && define-active — never full named FIFO.
static bool aura_critical_bypass_covered_remount_allowed() noexcept {
    return aura_hot_update_hard_storm_active() == 0 &&
           aura_hot_update_allow_critical_bypass_sync_covered_remount() != 0 &&
           aura_hot_update_critical_bypass_remount_armed() != 0 &&
           aura_hot_update_relower_success_define_active() != 0;
}
extern "C" void aura_sync_remount_covered_named_live_closures(std::uint64_t mask,
                                                              std::uint64_t cap) {
    // AC2: mask idle / cap=0 → zero walk (no table lock).
    if (mask == 0 || cap == 0)
        return;
    // Issue #3785: reuse residual remount storm gate (storm>=2 Global/Both
    // or reemit throttle / force-skip). Soft Shape-only (storm==1) stays
    // decoupled (#2172). Issue #3812: critical-bypass does not waive unless
    // allow helper (policy+armed+define; never full named FIFO).
    {
        const auto storm = static_cast<std::uint64_t>(aura_hot_update_current_storm_level());
        if (g_residual_force_skip.load(std::memory_order_relaxed) != 0 || storm >= 2 ||
            aura_hot_update_should_throttle_reemit() != 0) {
            if (!aura_critical_bypass_covered_remount_allowed()) {
                g_reemit_success_sync_covered_budget_skip_total.fetch_add(
                    1, std::memory_order_relaxed);
                return;
            }
        }
    }
    // Issue #3976: idle define-side skips the named FIFO (not covered).
    // Issue #4025: leftovers stay MustDeopt / dual-fresh leave-native; quiet
    // residual remount nudge (armed when heal cleared define-active) owns
    // the remount — do not reopen #3976 as missing leave-native.
    if (aura_hot_update_relower_success_define_active() == 0)
        return;
    std::uint64_t ok = 0;
    std::uint64_t fail = 0;
    std::uint64_t leftover = 0;
    {
        std::unique_lock<std::shared_mutex> tlock(g_closure_table_mtx, std::defer_lock);
        if (aura::compiler::lock_order::is_held(aura::compiler::lock_order::Level::Workspace)) {
            if (!tlock.try_lock())
                return;
        } else {
            tlock.lock();
        }
        aura_lock_workspace_write();
        const std::size_t nslots = g_closure_func_ids.size();
        if (nslots == 0) {
            aura_unlock_workspace_write();
            return;
        }
        if (g_closure_stable_func_ids.size() < nslots)
            g_closure_stable_func_ids.resize(nslots, 0);
        if (g_closure_must_deopt.size() < nslots)
            g_closure_must_deopt.resize(nslots, 0);
        if (g_closure_bridge_epochs.size() < nslots)
            g_closure_bridge_epochs.resize(nslots, 0);
        if (g_closure_defuse_versions.size() < nslots)
            g_closure_defuse_versions.resize(nslots, 0);
        if (g_closure_env_gen.size() < nslots)
            g_closure_env_gen.resize(nslots, 0);
        const std::uint64_t live_env = aura_get_aot_live_env_frame_version();
        const std::uint64_t table_epoch = aura_aot_func_table_epoch();
        // Issue #4307: same fingerprint as the #4075 named walk.
        const auto linear_fp = aura_get_aot_live_linear_state_fingerprint();
        std::uint64_t used = 0;
        for (std::size_t cid = 0; cid < nslots; ++cid) {
            if (cid < g_closure_freed.size() && g_closure_freed[cid] != 0)
                continue;
            const std::uint32_t sid = g_closure_stable_func_ids[cid];
            if (sid == 0)
                continue; // AC3: anon / pure-anon stay residual / #2950
            // Issue #3229 / #3607 / #3976: mask only gates "a clean
            // success happened"; it is NOT a sid bitmap. Idle returned
            // above. Remount iff covers_define (fail-close: unrecorded
            // id stays residual).
            if (aura_hot_update_relower_success_covers_define(sid) == 0)
                continue;
            if (used >= cap) {
                ++leftover; // AC4: overflow → residual still rotates
                continue;
            }
            ++used;
            if (remount_or_force_deopt_unlocked_no_call_time_counter(
                    static_cast<std::int64_t>(cid), live_env, linear_fp, table_epoch) != 0) {
                // Issue #3503: env_gen only; MustDeopt stays if dual-fresh miss.
                note_capture_remount_ok_keep_epochs_unlocked(cid, live_env);
                ++ok;
            } else {
                ++fail;
            }
        }
        aura_unlock_workspace_write();
    }
    if (ok)
        g_reemit_success_sync_covered_ok_total.fetch_add(ok, std::memory_order_relaxed);
    if (fail)
        g_reemit_success_sync_covered_fail_total.fetch_add(fail, std::memory_order_relaxed);
    if (leftover)
        g_reemit_success_sync_covered_cap_hit_total.fetch_add(leftover, std::memory_order_relaxed);
    if (ok || fail || leftover)
        aura_bump_reemit_success_sync_covered_remount_totals(ok, fail, leftover);
    // Issue #3227: successful covered remount may relocate linear roots.
    // Issue #3448: last==0 green face still drops.
    // Issue #3578: (void) is observability — counters + next owned gate
    // consume the result; not an immediate commit-barrier. Quiet=unknown.
    if (ok > 0)
        (void)aura::compiler::typed_audit::rebind_linear_proof_after_root_migration();
}
// Issue #660 / #2092 / #2550: set the closure's name after allocation.
// Used by MakeClosure runtime to record the function's stable name
// (assigned by cache_define). Named create / first set_name always
// stamps a non-zero stable_func_id via aura_get_or_preserve_stable_func_id
// BEFORE the closure is callable — eliminates steady-state sid=0 for
// named closures (Issue #2550). Anonymous (null/empty name) stay sid=0
// by design and must take MustDeopt on reemit if not later named (#2542).
// #2175 backfill remains as a residual safety net only.
void aura_closure_set_name(int64_t closure_id, const char* name) {
    closure_id = decode_jit_closure_id(closure_id);
    if (closure_id < 0)
        return;
    const std::string name_str = name ? name : std::string();
    const bool named = !name_str.empty();
    const auto cid = static_cast<size_t>(closure_id);
    {
        std::unique_lock<std::shared_mutex> tlock(g_closure_table_mtx);
        aura_lock_workspace_write();
        // Issue #1709: require allocated slot (func_ids), not only names column.
        if (cid < g_closure_func_ids.size() && cid < g_closure_names.size()) {
            g_closure_names[cid] = name_str;
        }
        // Issue #2550: named → get_or_preserve (never leave sid=0). Empty /
        // null name → anonymous sid=0. Same-name redefine preserves the map
        // entry (get_or_preserve returns existing id) so stored sid stays
        // process-stable for that name until clear_stable_func_id_map.
        // Do NOT call get_or_preserve under workspace+table locks: the sid
        // map mutex + HotUpdateRegistry notify re-enter process-wide state
        // and smash the caller frame (SIGBUS pc=0x1 in stamp_batch AC3).
        if (cid < g_closure_func_ids.size()) {
            if (cid >= g_closure_stable_func_ids.size())
                g_closure_stable_func_ids.resize(g_closure_func_ids.size(), 0);
            if (!named)
                g_closure_stable_func_ids[cid] = 0; // anonymous by design
        }
        // Issue #2238: alloc-time / set_name-time policy. If policy is on
        // AND the caller passed an empty name (nullptr or ""), the closure
        // stays anonymous + sid=0 (per #2175 AC3 — empty name never
        // backfills). Such a closure cannot participate in stable-id remap;
        // if it later binds to AOT native code, post-reemit safety depends
        // solely on the MustDeopt / call-time checks. Setting MustDeopt
        // here forces the next call to interpreter-only (gating at
        // aura_jit_runtime.cpp:1591 already implemented for #2128), so
        // no native ptr install happens — the AOT bind path simply
        // sees MustDeopt and refuses to install (AC1 "force MustDeopt +
        // never install native ptr" branch). Already-stamped sids (non-
        // zero) never enter this branch, so the residual backfill path
        // (#2175 / #2550 safety net) stays untouched for empty names.
        if (g_require_stable_id_for_aot.load(std::memory_order_relaxed) != 0 && !named &&
            cid < g_closure_must_deopt.size() && cid < g_closure_func_ids.size() &&
            (cid >= g_closure_freed.size() || g_closure_freed[cid] == 0)) {
            g_closure_must_deopt[cid] = 1;
            g_anonymous_aot_reject_total.fetch_add(1, std::memory_order_relaxed);
        }
        aura_unlock_workspace_write();
    }
    if (!named)
        return;
    int preserved = 0;
    const auto sid = aura_get_or_preserve_stable_func_id(name, &preserved);
    (void)preserved;
    std::unique_lock<std::shared_mutex> tlock(g_closure_table_mtx);
    aura_lock_workspace_write();
    if (cid < g_closure_func_ids.size()) {
        if (cid >= g_closure_stable_func_ids.size())
            g_closure_stable_func_ids.resize(g_closure_func_ids.size(), 0);
        g_closure_stable_func_ids[cid] = sid; // never leave 0 for named
        if (cid >= g_closure_binding_epoch.size())
            g_closure_binding_epoch.resize(g_closure_func_ids.size(), 0);
        g_closure_binding_epoch[cid] = aura_lookup_stable_func_id_epoch(name);
        if (cid >= g_closure_binding_recycle_serial.size())
            g_closure_binding_recycle_serial.resize(g_closure_func_ids.size(), 0);
        g_closure_binding_recycle_serial[cid] =
            aura_lookup_stable_func_id_recycle_serial(name); // #4339
    }
    aura_unlock_workspace_write();
}
// Issue #2238: dedicated C-linkage policy check for AOT bind sites.
// Called by AOT install path BEFORE installing native ptr. Returns 1
// when the caller must set MustDeopt + never install native ptr
// (anonymous AOT-bound closure under strict policy). Returns 0 when
// install is permitted (either policy off, closure has sid, or
// closure is freed). Independent of aura_closure_set_name's own
// policy check so callers can gate installs explicitly (useful when
// the AOT install path doesn't go through set_name).
extern "C" int aura_closure_check_aot_stable_id_policy(int64_t closure_id) noexcept {
    if (closure_id < 0)
        return 0;
    if (g_require_stable_id_for_aot.load(std::memory_order_relaxed) == 0)
        return 0;
    const auto cid = static_cast<std::size_t>(closure_id);
    std::shared_lock<std::shared_mutex> tlock(g_closure_table_mtx);
    if (cid >= g_closure_func_ids.size())
        return 0;
    if (cid < g_closure_freed.size() && g_closure_freed[cid] != 0)
        return 0;
    const bool has_sid =
        (cid < g_closure_stable_func_ids.size() && g_closure_stable_func_ids[cid] != 0);
    const bool has_name = (cid < g_closure_names.size() && !g_closure_names[cid].empty());
    if (has_sid || has_name)
        return 0; // permit
    // Anonymous + sid=0 under strict policy → reject. Bump counter.
    g_anonymous_aot_reject_total.fetch_add(1, std::memory_order_relaxed);
    return 1;
}
// Issue #2092 / #2369: live-closure remap after successful reemit.
//
// Contract (Issue #2369 / #2542 — production sole primary key + full restamp):
//   After reemit success, every live closure is either:
//     (A) remapped by stored/backfilled stable_func_id + epoch restamp, or
//     (B) MustDeopt + batch_deopt_for(name) — never silently left stale.
//   Name-fallback rewrite is LEGACY ONLY, off by default, gated by
//   aura_set_remap_name_fallback_enabled (migration tests). Production
//   security defaults force the flag off (#2369).
//
// Display name is unstable under redefine / gensym / multi-define same
// name; a name-only rewrite can silently attach an old closure to a new
// define's stable id. Primary key = closure's stored stable_func_id
// (stamped in aura_closure_set_name via get_or_preserve — #2550). Residual
// #2175/#2542 backfill stamps sid=0 named closures (pre-#2550 only), then remaps by
// that sid (stable_func_id path — not name-fallback rewrite).
//
// Issue #2542: no silent skip for anonymous (sid=0 + empty name) —
// force MustDeopt on reemit success. Hit path also restamps env_gen to
// live env-frame generation so remount PRIMARY axis stays aligned.
//
// Hold the exclusive table lock so concurrent calls observe either
// fully-old or fully-new (func_id + epoch) for each slot (AC4 —
// preserves #2013 torn-write contract).
//
// Issue #2128: two-phase candidate handling —
//   1) Mark MustDeoptBeforeNextCall on every live reemit candidate.
//   2) Remap when stable_func_id matches and clear the flag; on miss
//      keep MustDeopt + batch_deopt_for so the next aura_closure_call
//      force-deopts instead of running old native.
// Issue #4308: defined after the jit tables. Caller holds the workspace write lock.
static std::int64_t jit_id_for_registered_name(const char* name) noexcept;
extern "C" std::uint64_t aura_remap_live_closures_after_reemit(const std::uint32_t* stable_ids,
                                                               std::size_t n,
                                                               std::uint64_t new_bridge_epoch) {
    if (!stable_ids || n == 0)
        return 0;
    // Build unordered_set for O(1) membership (Issue #2092 goal 3).
    std::unordered_set<std::uint32_t> reemit_ids;
    reemit_ids.reserve(n * 2);
    for (std::size_t i = 0; i < n; ++i) {
        if (stable_ids[i] != 0)
            reemit_ids.insert(stable_ids[i]);
    }
    if (reemit_ids.empty())
        return 0;
    const std::uint64_t host_defuse = aura_get_aot_defuse_version();
    const std::uint64_t live_env = aura_get_aot_live_env_frame_version();
    const bool name_fallback = g_remap_name_fallback_enabled.load(std::memory_order_acquire);
    std::unique_lock<std::shared_mutex> tlock;
    if (!lock_closure_table_under_workspace(tlock))
        return 0;
    aura_lock_workspace_write();
    // Ensure parallel vectors are sized (older snapshots / tests).
    const std::size_t nslots = g_closure_func_ids.size();
    if (nslots == 0) {
        // AC4 #2542: empty live set → zero extra work beyond the empty check.
        aura_unlock_workspace_write();
        return 0;
    }
    if (g_closure_must_deopt.size() < nslots)
        g_closure_must_deopt.resize(nslots, 0);
    if (g_closure_stable_func_ids.size() < nslots)
        g_closure_stable_func_ids.resize(nslots, 0);
    if (g_closure_env_gen.size() < nslots)
        g_closure_env_gen.resize(nslots, 0);
    if (g_closure_bridge_epochs.size() < nslots)
        g_closure_bridge_epochs.resize(nslots, 0);
    if (g_closure_defuse_versions.size() < nslots)
        g_closure_defuse_versions.resize(nslots, 0);
    if (g_closure_cow_gens.size() < nslots)
        g_closure_cow_gens.resize(nslots, 0); // Issue #2547
    std::uint64_t remapped = 0;
    std::uint64_t name_fallback_count = 0;
    std::uint64_t must_deopt_set = 0;
    std::uint64_t live_seen = 0;
    for (std::size_t cid = 0; cid < nslots; ++cid) {
        if (cid < g_closure_freed.size() && g_closure_freed[cid] != 0)
            continue;
        ++live_seen;
        // Primary key: closure's stored stable_func_id (Issue #2092).
        std::uint32_t cid_stable_id = g_closure_stable_func_ids[cid];
        const bool named = cid < g_closure_names.size() && !g_closure_names[cid].empty();
        const char* cname = named ? g_closure_names[cid].c_str() : nullptr;
        // Issue #2175 / #2542 / #2550 / #2605: residual named sid==0 →
        // one-shot residual_backfill via aura_get_or_preserve_stable_func_id.
        // Steady-state named create already stamps non-zero (#2550), so this
        // is rare (upgrade / aura_test_force_closure_stable_func_id residual
        // only). If the resulting sid is in the reemit set, fall through to
        // the normal membership remap. Independent of
        // g_remap_name_fallback_enabled (stable_id path, not rewrite).
        // Policy table (#2605): residual_backfill is a distinct dashboard
        // axis from assign / preserve (map create) — same counter as #2175
        // exposed under stable-id-residual-backfill-* query aliases.
        bool via_backfill = false;
        if (cid_stable_id == 0 && named) {
            // Issue #2638: hard cap on residual sid=0 backfill. When
            // the cumulative backfill would exceed the configured cap,
            // force MustDeopt + bump cap-hit counter rather than invent
            // further ids (fail-closed). env AURA_RESIDUAL_SID0_CAP=0
            // → unlimited (Soft / sandbox=off / tests). Weak default
            // 0 when orch module not linked (fn ? fn() : 0 ternary).
            // aura_residual_sid0_cap_default is defined in this TU
            // (line 1934) so no ternary needed; aura_get_aot_metrics
            // returns g_aot_metrics from aura_jit_bridge.cpp.
            const std::uint64_t cap_e = aura_residual_sid0_cap_default();
            if (cap_e > 0) {
                auto* m = static_cast<aura::compiler::CompilerMetrics*>(aura_get_aot_metrics());
                const std::uint64_t cur_backfill =
                    m ? m->live_closure_stable_id_backfill_total.load(std::memory_order_relaxed)
                      : 0;
                if (cur_backfill >= cap_e) {
                    aura_bump_live_closure_residual_cap_hit_total(1);
                    aura_closure_set_must_deopt(static_cast<std::int64_t>(cid), 1);
                    continue;
                }
            }
            // Prefer existing map entry; preserve assigns if missing so
            // post-reemit restamp is not blocked by sid=0 residual.
            std::uint32_t looked_up = aura_lookup_stable_func_id(cname);
            if (looked_up == 0)
                looked_up = aura_get_or_preserve_stable_func_id(cname, nullptr);
            if (looked_up != 0) {
                g_closure_stable_func_ids[cid] = looked_up;
                if (cid >= g_closure_binding_epoch.size())
                    g_closure_binding_epoch.resize(g_closure_func_ids.size(), 0);
                g_closure_binding_epoch[cid] = aura_lookup_stable_func_id_epoch(cname);
                if (cid >= g_closure_binding_recycle_serial.size())
                    g_closure_binding_recycle_serial.resize(g_closure_func_ids.size(), 0);
                g_closure_binding_recycle_serial[cid] =
                    aura_lookup_stable_func_id_recycle_serial(cname); // #4339
                cid_stable_id = looked_up;
                via_backfill = true;
                aura_bump_live_closure_stable_id_backfill_total(1);
            }
        }
        (void)via_backfill;
        std::uint32_t match_id = 0;
        bool via_name_fallback = false;
        bool name_candidate_no_remap = false;
        if (cid_stable_id != 0 && reemit_ids.count(cid_stable_id)) {
            // Issue #4330: a recycled sid can alias a live peer closure. The
            // raw stamp alone is not ownership (#3549 mangle_epoch face):
            // when the closure's own name no longer binds to its stamped sid
            // (owner map cleared, sid retired and re-preserved by another
            // eval), a membership match would restamp this closure onto the
            // new eval's native. Fail-closed: MustDeopt stays set and the
            // bridge/table/env/cow/defuse stamps keep the old generation —
            // the call takes the safe fallback instead of the new native.
            // Unnamed (anon) closures keep the raw-membership contract.
            if (named && cname != nullptr) {
                const std::uint32_t bound_now = aura_lookup_stable_func_id(cname);
                if (bound_now != cid_stable_id) {
                    g_closure_must_deopt[cid] = 1;
                    ++must_deopt_set;
                    aura_bump_live_closure_must_deopt_kept_total(1);
                    continue;
                }
                // Issue #4337: the #4330 name-binding check cannot see a
                // same-name recycle — after an owner-scoped clear,
                // pop_retired can hand the same integer to another eval
                // that preserves the same display name, so bound_now ==
                // the raw stamp. Compare generations instead: the
                // closure's recorded mangle epoch vs the binding the
                // current owner holds. A mismatch means the sid was
                // retired and re-preserved cross-eval — fail-closed with
                // the same shape as #4330 (MustDeopt stays set, no
                // restamp). Recorded 0 (legacy stamps / test-forged sids)
                // skips the generation check; the #4330 arm still applies.
                if (cid < g_closure_binding_epoch.size()) {
                    const std::uint64_t bound_epoch = aura_lookup_stable_func_id_epoch(cname);
                    if (g_closure_binding_epoch[cid] != 0 && bound_epoch != 0 &&
                        bound_epoch != g_closure_binding_epoch[cid]) {
                        g_closure_must_deopt[cid] = 1;
                        ++must_deopt_set;
                        aura_bump_live_closure_must_deopt_kept_total(1);
                        continue;
                    }
                    // Issue #4339: the #4337 epoch inequality cannot see a
                    // same-epoch recycle — under the owner-scoped freeze
                    // (#2841/#3605) the retired sid is re-preserved with an
                    // EQUAL nonzero mangle epoch, so the epoch check above
                    // washes. The per-sid recycle serial still moves on every
                    // pool re-preservation; a mismatch takes the same
                    // fail-closed miss shape. Both 0 values are meaningful
                    // (fresh-sid binding) — plain equality, no legacy skip.
                    const std::uint64_t bound_serial =
                        aura_lookup_stable_func_id_recycle_serial(cname);
                    const std::uint64_t cid_serial = cid < g_closure_binding_recycle_serial.size()
                                                         ? g_closure_binding_recycle_serial[cid]
                                                         : std::uint64_t{0};
                    if (bound_serial != cid_serial) {
                        g_closure_must_deopt[cid] = 1;
                        ++must_deopt_set;
                        aura_bump_live_closure_must_deopt_kept_total(1);
                        continue;
                    }
                }
            }
            match_id = cid_stable_id;
        } else if (named) {
            // Name → latest stable id. If that id is in the reemit set,
            // this closure is a reemit candidate even without a prior stamp.
            const std::uint32_t looked_up = aura_lookup_stable_func_id(cname);
            if (looked_up != 0 && reemit_ids.count(looked_up)) {
                // Issue #2605: named name invent is a policy-violation
                // dashboard signal (steady-state should be 0 after #2550).
                // Legacy migration (#2369 AC3) may still remount when
                // name_fallback is explicitly enabled; production keeps
                // the flag off. AURA_NAMED_NAME_FALLBACK_HARD=1 refuses
                // invent entirely (Full strategy fail-closed).
                static const bool hard = [] {
                    const char* e =
                        ::aura::config::raw(::aura::config::Key::AURA_NAMED_NAME_FALLBACK_HARD);
                    return e != nullptr && e[0] == '1' && e[1] == '\0';
                }();
                if (name_fallback && !hard) {
                    // Legacy invent remount (migration tests only).
                    match_id = looked_up;
                    via_name_fallback = true;
                    aura_bump_live_closure_named_name_fallback_reject_total(1);
                } else {
                    // Production / hard: force deopt, never invent for named.
                    name_candidate_no_remap = true;
                    if (name_fallback && hard)
                        aura_bump_live_closure_named_name_fallback_reject_total(1);
                    // Issue #2128: cannot silently keep old native for a
                    // define that just reemitted — force deopt on next call.
                }
            }
        }
        // Issue #2542 AC2: anonymous / residual sid=0 with no match —
        // force MustDeopt (no silent leave-stale on reemit success).
        if (match_id == 0 && !name_candidate_no_remap) {
            if (cid_stable_id == 0 && !named) {
                g_closure_must_deopt[cid] = 1;
                ++must_deopt_set;
                aura_bump_live_closure_must_deopt_kept_total(1);
            }
            continue;
        }
        // Issue #2128 phase 1: candidate always starts with must-deopt
        // until a successful retarget clears it.
        g_closure_must_deopt[cid] = 1;
        ++must_deopt_set;
        if (match_id == 0) {
            // Issue #2369 / #2233 / #2542 miss path: no name-based rewrite.
            // MustDeopt stays set; batch_deopt sibling natives by name;
            // bump must_deopt_kept so Agents see hit vs miss explicitly.
            if (named)
                aura_jit_batch_deopt_for(cname, new_bridge_epoch);
            aura_bump_live_closure_must_deopt_kept_total(1);
            continue;
        }
        // Issue #4308: match_id is the AOT stable id. g_closure_func_ids
        // indexes g_jit_fns (primary or overflow). Dispatch prefers that
        // column over the name map, so storing the stable id runs whatever
        // ScalarFn already occupies g_jit_fns[match_id]. Point a named
        // closure at the jit id whose body is the ScalarFn just registered
        // under cname. A name-map miss leaves the existing jit index and
        // does not publish match_id. Stable-id membership still restamps
        // below (#2542). This path does not bump g_aot_table_epoch.
        g_closure_stable_func_ids[cid] = match_id;
        if (cid >= g_closure_binding_epoch.size())
            g_closure_binding_epoch.resize(g_closure_func_ids.size(), 0);
        g_closure_binding_epoch[cid] =
            (named && cname != nullptr) ? aura_lookup_stable_func_id_epoch(cname) : 0;
        if (cid >= g_closure_binding_recycle_serial.size())
            g_closure_binding_recycle_serial.resize(g_closure_func_ids.size(), 0);
        g_closure_binding_recycle_serial[cid] =
            (named && cname != nullptr) ? aura_lookup_stable_func_id_recycle_serial(cname)
                                        : std::uint64_t{0}; // #4339
        // Issue #4417: keep the pre-remap stamps so a remount failure can
        // roll the fresh keys back. Saved above the jit-id store so the
        // #3503 cite window still reaches the MustDeopt clear.
        const auto pre_bridge = g_closure_bridge_epochs[cid];
        const auto pre_env = g_closure_env_gen[cid];
        const auto pre_cow =
            cid < g_closure_cow_gens.size() ? g_closure_cow_gens[cid] : std::uint64_t{0};
        const auto pre_table =
            cid < g_closure_table_epochs.size() ? g_closure_table_epochs[cid] : std::uint64_t{0};
        const std::int64_t jit_id = (named && cname != nullptr) ? jit_id_for_registered_name(cname)
                                                                : static_cast<std::int64_t>(-1);
        if (jit_id >= 0)
            g_closure_func_ids[cid] = jit_id;
        // Atomic-from-callers' view: remaining fields under exclusive table lock.
        g_closure_bridge_epochs[cid] = jit_closure_bridge_stamp_now();
        stamp_closure_table_epoch_locked(cid); // Issue #3471: remap retargeted catalog
        // Issue #2542: restamp env_gen to live env-frame generation so
        // remount PRIMARY axis (#2272) aligns after reemit.
        g_closure_env_gen[cid] = live_env;
        // Issue #2547: restamp cow_gen_at_capture to live workspace COW gen
        // on reemit remount (same-workspace restamp; still not cross-write).
        if (cid < g_closure_cow_gens.size())
            g_closure_cow_gens[cid] = aura_get_live_workspace_cow_gen();
        g_closure_must_deopt[cid] = 0; // remapped → clear force-deopt
        // Issue #4418: retarget (jit_id >= 0) drops the foreign-slot belt.
        // A name-map miss or unnamed hit leaves it, so MustDeopt stays.
        if (jit_id < 0 && closure_slot_foreign_unlocked(cid))
            g_closure_must_deopt[cid] = 1;
        else
            closure_slot_foreign_clear_unlocked(cid);
        closure_remount_fail_sticky_clear_unlocked(cid);
        invalidate_closure_cache_for(static_cast<std::int64_t>(cid));
        ++remapped;
        // Issue #2233 / #2542: post-reemit stamp metric — hit path.
        aura_bump_live_closure_epoch_restamp_total(1);
        // Issue #2234 / #2503: remount BEFORE restamping defuse so the
        // consistency gate sees the pre-reemit stamp (hit: stamped
        // defuse == live; miss: stamped defuse behind live). Fail path
        // shares remount_or_force_deopt_unlocked (MustDeopt + batch_deopt).
        // Unlocked: exclusive g_closure_table_mtx already held.
        int remount_ok = 1;
        if (aura_closure_has_env_or_linear_captures_unlocked(static_cast<std::int64_t>(cid))) {
            const auto live_linear_fp = aura_get_aot_live_linear_state_fingerprint();
            remount_ok = remount_or_force_deopt_unlocked(static_cast<std::int64_t>(cid), live_env,
                                                         live_linear_fp, new_bridge_epoch);
        }
        // Issue #4417: do not publish host_defuse after a remount failure,
        // and roll the fresh stamps back. MustDeopt stays sticky across
        // the #2128 consume until a later remount returns success.
        // Issue #2092: defuse lag is this remap's pre-restamp window
        // (host moved, the closure stamp has not). Keep the bridge epoch
        // so name-fallback still observes the new table generation.
        // Other fail reasons roll that epoch back too.
        if (remount_ok != 0) {
            g_closure_defuse_versions[cid] = host_defuse;
        } else {
            const bool defuse_lag = aura_last_remount_fail_reason() ==
                                    static_cast<std::uint8_t>(RemountFailReason::Defuse);
            if (!defuse_lag)
                g_closure_bridge_epochs[cid] = pre_bridge;
            g_closure_env_gen[cid] = pre_env;
            if (cid < g_closure_cow_gens.size())
                g_closure_cow_gens[cid] = pre_cow;
            if (cid < g_closure_table_epochs.size())
                g_closure_table_epochs[cid] = pre_table;
        }
        if (via_name_fallback)
            ++name_fallback_count;
    }
    aura_unlock_workspace_write();
    if (name_fallback_count > 0) {
        // Issue #2092: bump the legacy name-fallback counter via the
        // C-linkage helper in aura_jit_bridge.cpp.
        aura_bump_live_closure_remap_name_fallback_total(name_fallback_count);
    }
    // Issue #2542: restamp coverage ratio helper for dashboards
    // (restamped / live_seen). Stored via metrics when available.
    if (live_seen > 0) {
        // Coverage is observable as epoch_restamp / live; optional note
        // via existing counters only (no new process-global required).
        (void)live_seen;
    }
    // Issue #2128: only residual flags (remap miss) count — remapped
    // candidates cleared must_deopt above.
    const auto still_flagged = must_deopt_set > remapped ? (must_deopt_set - remapped) : 0;
    if (still_flagged > 0)
        aura_bump_must_deopt_before_next_call_total(still_flagged);
    return remapped;
}
// Issue #4094: owner hooks for the closure-capture production face. Strong
// defs in service.ixx, weak fail-closed stubs in
// aura_jit_prim_dispatch_stub.cpp (same wiring as the #4093 cell/hash
// hooks); unwired owner → face off.
extern "C" int aura_jit_owner_require_effect(std::uint16_t bits, const char* op) noexcept;
extern "C" int aura_jit_owner_sandbox_mode(void) noexcept;
extern "C" int aura_jit_owner_check_isolation(std::uint64_t target_tenant, std::uint64_t ref_tenant,
                                              std::uint16_t bits, const char* op) noexcept;
// Issue #4094: explicit-context capture — the gated write body shared by the
// production ABI and the checked seam (#4036 aura_free_closure_checked
// shape: light-link test binaries shadow the strong owner hooks with weak
// fail-closed stubs, so tests drive caller/face explicitly; same body, no
// second model). Tenant arms are free's (#4036): a foreign-stamped slot
// refuses the capture and a legacy unstamped (0) slot fails closed under
// Strict / multi-tenant; the deny routes through the owner's
// check_workspace_isolation (IsolationDeny SE, fiber id + Mutation epoch)
// and stores nothing. Soft/Off (mode 0): the face probe precedes any
// g_closure_tenants load — no choke, no stamp read, today's store
// (zero-cost contract).
extern "C" void aura_jit_ev_req_arena_promote_val(std::int64_t raw_val, const char* site)
    __attribute__((weak));
extern "C" void aura_closure_capture_checked(int64_t closure_id, int64_t idx, int64_t val,
                                             std::uint64_t caller_tenant, int sandbox_mode) {
    // Issue #6085 (G1): promote RequestArena-owned captures BEFORE acquiring
    // g_closure_table_mtx / workspace write lock so shared JIT closures never
    // hold dangling RequestArena references and lock order is preserved.
    if ((aura_gc_barrier_load() & kAuraGcBarrierArena) != 0 &&
        aura_jit_ev_req_arena_promote_val != nullptr) {
        aura_jit_ev_req_arena_promote_val(val, "env-set");
    }
    // Issue #157 Phase 2 + #1361: table mutex + workspace write when hooked.
    closure_id = decode_jit_closure_id(closure_id);
    std::unique_lock<std::shared_mutex> tlock(g_closure_table_mtx);
    aura_lock_workspace_write();
    if (closure_id < 0) {
        aura_unlock_workspace_write();
        return;
    }
    size_t cid = static_cast<size_t>(closure_id);
    // Issue #1709 / #1890: check func_ids (canonical) AND envs — not envs alone.
    // Also refuse when parallel vectors desynced (partial resize failure).
    if (!closure_vectors_consistent_unlocked()) {
        g_closure_table_vector_desync_prevented.fetch_add(1, std::memory_order_relaxed);
        aura_unlock_workspace_write();
        return;
    }
    if (!closure_slot_in_bounds(cid)) {
        aura_unlock_workspace_write();
        return;
    }
    // Issue #1361: refuse capture into a freed slot
    if (cid < g_closure_freed.size() && g_closure_freed[cid] != 0) {
        aura_unlock_workspace_write();
        return;
    }
    // Issue #4094: production-face tenant gate — the same arms as
    // aura_free_closure_checked (#4036), after the bounds/freed checks and
    // before any env mutation (the env cell stays untouched on deny; one
    // gate covers the arena and heap store paths below).
    if (sandbox_mode != 0) {
        const std::uint64_t slot_tenant =
            (cid < g_closure_tenants.size()) ? g_closure_tenants[cid] : 0;
        const bool foreign = slot_tenant != 0 && slot_tenant != caller_tenant;
        const bool unstamped_strict =
            slot_tenant == 0 && (::aura::core::sandbox::is_strict() ||
                                 ::aura::core::provenance::multi_tenant_env_active());
        if (foreign || unstamped_strict) {
            (void)aura_jit_owner_check_isolation(caller_tenant, slot_tenant,
                                                 aura::compiler::security::kEffectMutate,
                                                 "closure-capture");
            aura_unlock_workspace_write();
            return;
        }
    }
    // Issue #1309: only arena-mode closures (is_arena==1) use freeable env storage.
    // Heap-only closures must never enter this path (pre-#1309 used cid < size()
    // which mis-routed heap closures into arena storage).
    const bool is_arena = cid < g_closure_is_arena.size() && g_closure_is_arena[cid] != 0;
    if (is_arena && cid < g_arena_closure_envs.size()) {
        int64_t*& arena_ptr = g_arena_closure_envs[cid];
        if (arena_ptr) {
            size_t asz =
                cid < g_arena_closure_env_sizes.size() ? g_arena_closure_env_sizes[cid] : 0;
            if (idx >= 0 && static_cast<size_t>(idx) >= asz) {
                const size_t need = static_cast<size_t>(idx) + 4;
                const size_t new_size = asz * 2 > need ? asz * 2 : need;
                int64_t* new_env =
                    static_cast<int64_t*>(::aura::core::c_alloc(new_size * sizeof(int64_t)));
                if (new_env) {
                    for (size_t i = 0; i < asz; ++i)
                        new_env[i] = arena_ptr[i];
                    for (size_t i = asz; i < new_size; ++i)
                        new_env[i] = 0;
                    ::aura::core::c_free(arena_ptr);
                    arena_ptr = new_env;
                    if (cid >= g_arena_closure_env_sizes.size())
                        g_arena_closure_env_sizes.resize(cid + 1, 0);
                    g_arena_closure_env_sizes[cid] = new_size;
                    asz = new_size;
                }
            }
            if (idx >= 0 && static_cast<size_t>(idx) < asz)
                arena_ptr[static_cast<size_t>(idx)] = val;
            aura_unlock_workspace_write();
            return;
        }
        // First capture: allocate freeable env (Issue #1310: malloc, not TL
        // bump arena — reset can free without leaking).
        size_t env_size = static_cast<size_t>(idx) + 4; // pad for future captures
        int64_t* arena_env =
            static_cast<int64_t*>(::aura::core::c_alloc(env_size * sizeof(int64_t)));
        if (arena_env) {
            for (size_t i = 0; i < env_size; ++i)
                arena_env[i] = 0;
            arena_env[static_cast<size_t>(idx)] = val;
            arena_ptr = arena_env;
            // Issue #1302: record allocation size for OOB-safe reads.
            if (cid >= g_arena_closure_env_sizes.size())
                g_arena_closure_env_sizes.resize(cid + 1, 0);
            g_arena_closure_env_sizes[cid] = env_size;
            aura_unlock_workspace_write();
            return;
        }
    }
    // Heap-only path (or malloc OOM fallback): use g_closure_envs vector
    auto& env = g_closure_envs[cid];
    if (static_cast<size_t>(idx) >= env.size())
        env.resize(static_cast<size_t>(idx) + 1);
    env[static_cast<size_t>(idx)] = val;
    aura_unlock_workspace_write();
}
void aura_closure_capture(int64_t closure_id, int64_t idx, int64_t val) {
    // Issue #4094: production-face Mutate choke (#3720/#4018 parity). When
    // the face is armed (sandbox_mode != 0) a caller with no Mutate grant
    // never reaches the store; Soft/Off (mode 0) keeps today's store and
    // never consults the grant. Deny → no store (checked seam not entered).
    const int face = aura_jit_owner_sandbox_mode();
    if (face != 0 && aura_jit_owner_require_effect(aura::compiler::security::kEffectMutate,
                                                   "closure-capture") == 0)
        return;
    aura_closure_capture_checked(closure_id, idx, val, aura_jit_owner_capability_tenant(), face);
}
// Issue #5173: OpCapture / OpCaptureRef publish the closure env the
// interpreter writes while lowering a lambda. That store is compiler
// plumbing, the same class as aura_cell_set_jit_bind. Routing it through
// aura_closure_capture's Mutate choke dropped every capture in a
// session-less exec_jit (production face, no Mutate grant): the closure
// ran with an empty env, user arguments landed on the capture slots, and
// --jit returned a different number than the interpreter (a letrec
// countdown printed 0, fib printed 0, (f 3 100) printed 5050). The tenant
// gate stays; the user-mutation choke does not.
extern "C" void aura_closure_capture_jit(int64_t closure_id, int64_t idx, int64_t val) {
    aura_closure_capture_checked(closure_id, idx, val, aura_jit_owner_capability_tenant(),
                                 aura_jit_owner_sandbox_mode());
}
// Issue #4094: value-observation read for the capture ACs — the same
// unisolated diagnostic family as aura_closure_get_env_gen (not a JIT
// surface; the generated read path is unchanged). Returns the env cell
// (0 default for OOB / unallocated / freed).
extern "C" std::int64_t aura_closure_env_get(std::int64_t closure_id, std::int64_t idx) {
    closure_id = decode_jit_closure_id(closure_id);
    if (closure_id < 0)
        return 0;
    std::shared_lock<std::shared_mutex> tlock(g_closure_table_mtx);
    const auto cid = static_cast<std::size_t>(closure_id);
    if (cid >= g_closure_func_ids.size())
        return 0;
    if (cid < g_closure_freed.size() && g_closure_freed[cid] != 0)
        return 0;
    if (cid < g_closure_is_arena.size() && g_closure_is_arena[cid] != 0) {
        if (cid >= g_arena_closure_envs.size() || !g_arena_closure_envs[cid])
            return 0;
        const std::size_t asz =
            cid < g_arena_closure_env_sizes.size() ? g_arena_closure_env_sizes[cid] : 0;
        if (static_cast<std::size_t>(idx) >= asz)
            return 0;
        return g_arena_closure_envs[cid][static_cast<std::size_t>(idx)];
    }
    if (cid >= g_closure_envs.size())
        return 0;
    const auto& env = g_closure_envs[cid];
    if (static_cast<std::size_t>(idx) >= env.size())
        return 0;
    return env[static_cast<std::size_t>(idx)];
}
// === Registered compiled function table ===
struct JitFnEntry {
    int64_t (*fn)(int64_t*, uint32_t);
    int32_t local_count;
    int32_t arg_count;
    int32_t env_count;
};
// Issue #1304: primary table. func_id >= kJitPrimaryFnSlots is stored in
// the overflow map (no silent drop) and stays callable by id and by name.
static constexpr int kJitPrimaryFnSlots = 512;
static JitFnEntry g_jit_fns[kJitPrimaryFnSlots] = {{nullptr, 0, 0, 0}};
static std::unordered_map<int64_t, JitFnEntry> g_jit_fns_overflow;
// True when func_id indexes g_jit_fns. Overflow ids are not primary.
[[nodiscard]] static constexpr bool jit_id_in_primary(const std::int64_t func_id) noexcept
    post(r : r == (func_id >= 0 && func_id < kJitPrimaryFnSlots)) {
    return func_id >= 0 && func_id < kJitPrimaryFnSlots;
}
static std::atomic<std::uint64_t> g_jit_fns_overflow_registers{0};
static std::atomic<std::uint64_t> g_jit_fns_limit_warnings{0};
// Issue #660 Option 1: parallel name → entry map for cross-module
// closure identity. When a closure's func_id is out of bounds in the
// current module, the runtime falls back to looking up by name.
// Keyed by the function's stable name (assigned by cache_define as
// the user's define name, e.g. "fn-b#0").
static std::unordered_map<std::string, JitFnEntry, aura::core::TransparentStringHash,
                          std::equal_to<>>
    g_jit_fns_by_name;
// Issue #4405: IR func_id → define name for a ScalarFn that aura_register_fn
// published without a g_jit_fns_by_name row (AOT constructor / unnamed
// staging commit). Drop reads it so the pointer scan and per-cid MustDeopt
// see the slot the unnamed closure indexes. Not a closure table, not a
// query key, not a metrics field.
static std::unordered_map<int64_t, std::string> g_ir_func_define_names;
// Issue #4648: (creator name -> closure body func_ids) edges published
// by the JIT at every MakeClosure site (aura_note_ir_func_owner). The
// creator is the compiled function whose body allocates the closure, so
// it OWNS the closure's body. A nested lambda is compiled under its own
// symbol name ("__lambda__#<id>") -- neither the define nor define#...
// -- so the by-name walk and the #4405 func-id walk cannot see it, and
// the live closure is unnamed: nothing MustDeopts it and the held
// closure keeps running the pre-mutate ScalarFn after the define's
// hot update. The edge lets the define drop retire the nested lambda's
// ScalarFn slot and MustDeopt the closures that index it. Not a closure
// table, not a query key, not a metrics field.
static std::unordered_map<std::string, std::vector<int64_t>> g_ir_closure_creators;
static std::mutex g_ir_closure_creators_mtx;
// Bounded: the func_ids are module-relative, so a long-lived process
// that compiles many programs under the same creator name would
// otherwise grow this map without limit. Oldest edge first.
static constexpr std::size_t kMaxClosureCreatorEdges = 32;
// Issue #4924: the bounded edge vector evicts its oldest edge, so the
// define drop's collector would no longer list that callee. A nested
// lambda's binding is "__lambda__#<id>" (neither the define nor
// define#...) and its live closure is unnamed, so nothing else MustDeopts
// it: the held closure kept the pre-mutate ScalarFn after the define's
// hot update. Remember the evicted func_ids per owner (bounded, same cap)
// and merge them into the drop's func_only_ids. A re-published edge
// clears its evicted mark. Not a closure table, not a query key, not a
// metrics field.
static std::unordered_map<std::string, std::vector<int64_t>> g_ir_closure_evicted;
// Issue #4387: constructor registrations observed while an AOT reload is
// staging. Published into the live tables only on commit. Rollback clears
// this vector and does not write g_jit_fns. Replaced pointers are the
// previous live ScalarFns overwritten by commit; drain drops cache entries
// and leftover slots that still hold them before dlclose.
struct JitReloadStage {
    int64_t func_id = -1;
    JitFnEntry entry{};
    std::string name;
    bool named = false;
    // Issue #4405: define name for an unnamed publish. Commit writes
    // g_ir_func_define_names and does not write g_jit_fns_by_name.
    std::string define_name;
};
static std::vector<JitReloadStage> g_jit_reload_staging;
using JitScalarFn = int64_t (*)(int64_t*, uint32_t);
static std::vector<JitScalarFn> g_jit_reload_replaced;
// Defined below. Register's post calls it, including for overflow ids.
static JitScalarFn jit_live_fn_for_id(const int64_t func_id) noexcept
    post(r : !jit_id_in_primary(func_id) || r == g_jit_fns[func_id].fn);
// Defined in aura_jit_bridge.cpp (strong) or the light-link stub (weak 0).
int aura_aot_jit_reload_staging_active(void);
// Issue #4308: jit index of the ScalarFn registered under name, or -1.
// Scans the primary table, then the overflow map. Does not take a lock
// and does not bump g_aot_table_epoch. Caller already holds the workspace
// write lock (aura_remap_live_closures_after_reemit).
static std::int64_t jit_id_for_registered_name(const char* name) noexcept {
    if (name == nullptr || name[0] == '\0')
        return -1;
    const auto nit = g_jit_fns_by_name.find(std::string_view(name));
    if (nit == g_jit_fns_by_name.end() || nit->second.fn == nullptr)
        return -1;
    const auto want = nit->second.fn;
    std::int64_t found = -1;
    for (int slot = 0; slot < kJitPrimaryFnSlots; ++slot) {
        if (g_jit_fns[slot].fn == want) {
            found = slot;
            break;
        }
    }
    if (found < 0) {
        for (const auto& ov : g_jit_fns_overflow) {
            if (ov.second.fn == want) {
                found = ov.first;
                break;
            }
        }
    }
    // Overflow ids stay resolvable (#1304). The first declaration of this
    // function is above the jit tables, so the post lives here.
    contract_assert(found < 0 || jit_live_fn_for_id(found) != nullptr);
    return found;
}
// pre: a live publish is either a primary slot or an overflow id (#1304).
// post: that id resolves to the same ScalarFn, including past the cap.
static void register_fn_entry(const int64_t func_id, int64_t (*const fn)(int64_t*, uint32_t),
                              int32_t local_count, int32_t arg_count, int32_t env_count)
    pre(fn == nullptr || func_id < 0 || jit_id_in_primary(func_id) ||
        func_id >= static_cast<std::int64_t>(kJitPrimaryFnSlots))
        post(func_id < 0 || fn == nullptr || jit_live_fn_for_id(func_id) == fn) {
    if (func_id < 0 || !fn)
        return;
    // Issue #4405: a fresh slot publish drops a stale func_id→define
    // binding. Unnamed commit restores it when the staged record carries
    // the define name (after this erase). A named publish leaves the
    // name map as the authority for the pointer scan.
    g_ir_func_define_names.erase(func_id);
    if (jit_id_in_primary(func_id)) {
        contract_assert(func_id >= 0 && func_id < kJitPrimaryFnSlots);
        g_jit_fns[func_id] = {fn, local_count, arg_count, env_count};
        return;
    }
    // Issue #1304: overflow path — keep callable via overflow map / name.
    contract_assert(func_id >= kJitPrimaryFnSlots);
    g_jit_fns_overflow[func_id] = {fn, local_count, arg_count, env_count};
    g_jit_fns_overflow_registers.fetch_add(1, std::memory_order_relaxed);
    if (g_jit_fns_limit_warnings.fetch_add(1, std::memory_order_relaxed) == 0) {
        std::fprintf(stderr,
                     "aura_register_fn: func_id=%lld exceeds %d primary table; "
                     "stored in overflow map (Issue #1304)\n",
                     static_cast<long long>(func_id), kJitPrimaryFnSlots);
    }
}
// Issue #4387: caller holds the workspace write lock.
static void note_jit_reload_replaced(JitScalarFn fn) {
    if (!fn)
        return;
    for (JitScalarFn p : g_jit_reload_replaced) {
        if (p == fn)
            return;
    }
    g_jit_reload_replaced.push_back(fn);
}
static bool jit_reload_replaced_holds(JitScalarFn fn) {
    if (!fn)
        return false;
    for (JitScalarFn p : g_jit_reload_replaced) {
        if (p == fn)
            return true;
    }
    return false;
}
static void stage_jit_reload_locked(int64_t func_id, int64_t (*fn)(int64_t*, uint32_t),
                                    int32_t local_count, int32_t arg_count, int32_t env_count,
                                    const char* name) {
    if (func_id < 0 || !fn)
        return;
    const bool named = name != nullptr && name[0] != '\0';
    for (auto& rec : g_jit_reload_staging) {
        if (rec.func_id != func_id || rec.named != named)
            continue;
        if (named && rec.name != name)
            continue;
        rec.entry = {fn, local_count, arg_count, env_count};
        return;
    }
    JitReloadStage rec;
    rec.func_id = func_id;
    rec.entry = {fn, local_count, arg_count, env_count};
    rec.named = named;
    if (named)
        rec.name = name;
    g_jit_reload_staging.push_back(std::move(rec));
}
static JitScalarFn jit_live_fn_for_id(const int64_t func_id) noexcept {
    if (jit_id_in_primary(func_id))
        return g_jit_fns[func_id].fn;
    if (func_id >= kJitPrimaryFnSlots) {
        auto it = g_jit_fns_overflow.find(func_id);
        if (it != g_jit_fns_overflow.end())
            return it->second.fn;
    }
    return nullptr;
}
// Issue #4521: ScalarFn pointers removed by define drops. A later
// publish of one of these is the pre-mutate restore, not a post-store
// reemit: the #4418 owner exclusion is waived for it and the quiet
// residual tick keeps MustDeopt while it sits in a slot. The set has its
// own mutex — record runs under the drop's workspace window, readers
// hold the closure-table unique (tick) or the workspace write lock
// (register). Dedup + bounded; drops are rare.
static constexpr std::size_t kMaxDefineDroppedFns = 256;
static std::vector<int64_t (*)(int64_t*, uint32_t)> g_define_dropped_fns;
static std::mutex g_define_dropped_fns_mtx;
static void
note_define_dropped_fns_locked(const std::vector<int64_t (*)(int64_t*, uint32_t)>& dropped) {
    std::scoped_lock lock(g_define_dropped_fns_mtx);
    for (auto fn : dropped) {
        if (!fn)
            continue;
        bool seen = false;
        for (auto p : g_define_dropped_fns) {
            if (p == fn) {
                seen = true;
                break;
            }
        }
        if (!seen)
            g_define_dropped_fns.push_back(fn);
    }
    if (g_define_dropped_fns.size() > kMaxDefineDroppedFns)
        g_define_dropped_fns.erase(g_define_dropped_fns.begin(),
                                   g_define_dropped_fns.end() -
                                       static_cast<std::ptrdiff_t>(kMaxDefineDroppedFns));
}
static bool fn_is_define_dropped_locked(int64_t (*fn)(int64_t*, uint32_t)) noexcept {
    if (!fn)
        return false;
    std::scoped_lock lock(g_define_dropped_fns_mtx);
    for (auto p : g_define_dropped_fns) {
        if (p == fn)
            return true;
    }
    return false;
}
// Issue #4521: resolves the closure slot's live fn through the same
// primary / overflow registry the drop cleared, then checks the
// dropped-pointer set. Caller holds the closure-table unique.
static bool jit_slot_fn_is_define_dropped_unlocked(std::size_t cid) noexcept {
    if (cid >= g_closure_func_ids.size())
        return false;
    const auto fid = g_closure_func_ids[cid];
    int64_t (*fn)(int64_t*, uint32_t) = nullptr;
    if (jit_id_in_primary(fid)) {
        fn = g_jit_fns[fid].fn;
    } else if (fid >= kJitPrimaryFnSlots) {
        auto it = g_jit_fns_overflow.find(fid);
        if (it != g_jit_fns_overflow.end())
            fn = it->second.fn;
    }
    return fn_is_define_dropped_locked(fn);
}
// Issue #4388: a try_jit cache hit samples these, then aura_register_fn*
// runs after the workspace write lock. A Workspace-held facade skips
// mutate_mtx_ and can bump the mutation epoch and drop native before
// that lock is acquired. The armed hit must not republish.
struct JitCacheHitRepublishTls {
    std::uint64_t epoch = 0;
    std::uint64_t drop_gen = 0;
    int armed = 0;
    int refused = 0;
};
inline thread_local JitCacheHitRepublishTls g_cache_hit_republish;
inline std::atomic<std::uint64_t> g_jit_define_drop_gen{0};
namespace {
    [[nodiscard]] bool cache_hit_republish_stale_after_lock() noexcept {
        if (g_cache_hit_republish.armed == 0)
            return false;
        if (aura::core::current_mutation_epoch() != g_cache_hit_republish.epoch)
            return true;
        return g_jit_define_drop_gen.load(std::memory_order_acquire) !=
               g_cache_hit_republish.drop_gen;
    }
} // namespace
extern "C" void aura_jit_cache_hit_republish_arm(std::uint64_t epoch, std::uint64_t drop_gen) {
    g_cache_hit_republish.epoch = epoch;
    g_cache_hit_republish.drop_gen = drop_gen;
    g_cache_hit_republish.refused = 0;
    g_cache_hit_republish.armed = 1;
}
extern "C" void aura_jit_cache_hit_republish_disarm(void) {
    g_cache_hit_republish.armed = 0;
}
extern "C" int aura_jit_cache_hit_republish_refused(void) {
    return g_cache_hit_republish.refused;
}
extern "C" std::uint64_t aura_jit_define_drop_gen(void) {
    return g_jit_define_drop_gen.load(std::memory_order_acquire);
}
void aura_register_fn(int64_t func_id, int64_t (*fn)(int64_t*, uint32_t), int32_t local_count,
                      int32_t arg_count, int32_t env_count) {
    // Issue #157 Phase 2: write lock — function registry mutation
    // must be exclusive vs readers in aura_closure_call (which
    // dereferences g_jit_fns[func_id]).
    // Issue #4387: while a reload is staging, keep the live table. Commit
    // publishes; rollback discards. The load is not on the call path.
    aura_lock_workspace_write();
    // Issue #4388: refuse a cache-hit republish that lost the epoch or
    // the define-drop generation while waiting for this write lock.
    if (cache_hit_republish_stale_after_lock()) {
        g_cache_hit_republish.refused = 1;
        aura_unlock_workspace_write();
        return;
    }
    if (aura_aot_jit_reload_staging_active())
        stage_jit_reload_locked(func_id, fn, local_count, arg_count, env_count, nullptr);
    else
        register_fn_entry(func_id, fn, local_count, arg_count, env_count);
    aura_unlock_workspace_write();
}
// Issue #4387: product runtime.c 2-arg aura_register_fn calls this weak
// hook. Forward into the strong 5-arg registrar (zero local/arg/env).
void aura_note_aot_constructor_jit_fn(int64_t func_id, int64_t fn_ptr) {
    auto* fn = aura::compiler::fn_from_bits<int64_t (*)(int64_t*, uint32_t)>(
        static_cast<std::uintptr_t>(fn_ptr));
    aura_register_fn(func_id, fn, 0, 0, 0);
}
// Issue #4405: bind an IR func_id to the define that owns the func_id-only
// ScalarFn. Call after aura_register_fn. While a reload is staging, the
// name stays on the unnamed staged record and commit publishes it; a
// failed reload discards it with the record. Otherwise write the live
// map. Does not write g_jit_fns_by_name and does not clear peer soft-stale.
void aura_note_ir_func_define(int64_t func_id, const char* name) {
    if (func_id < 0 || name == nullptr || name[0] == '\0')
        return;
    aura_lock_workspace_write();
    if (aura_aot_jit_reload_staging_active()) {
        for (auto& rec : g_jit_reload_staging) {
            if (rec.func_id == func_id && !rec.named) {
                rec.define_name = name;
                aura_unlock_workspace_write();
                return;
            }
        }
        JitReloadStage rec;
        rec.func_id = func_id;
        rec.named = false;
        rec.define_name = name;
        g_jit_reload_staging.push_back(std::move(rec));
        aura_unlock_workspace_write();
        return;
    }
    g_ir_func_define_names[func_id] = name;
    aura_unlock_workspace_write();
}
// Issue #4648: bind a closure body func_id to the function that
// creates the closure -- the owner of that body. The JIT publishes the
// edge at the MakeClosure site: the compiled function's name is the
// define name for a define's body, so dropping that define retires the
// nested lambda's ScalarFn slot and MustDeopts the closures that index
// it. The nested lambda's own symbol name ("__lambda__#<id>") is
// neither the define nor define#..., so the by-name walk and the
// #4405 func-id walk both miss it. Does not raise deopt_pending_count
// and does not bump table / C-bridge / defuse.
extern "C" void aura_note_ir_func_owner(int64_t func_id, const char* owner_name) {
    if (func_id < 0 || owner_name == nullptr || owner_name[0] == '\0')
        return;
    std::scoped_lock lock(g_ir_closure_creators_mtx);
    const std::string owner(owner_name);
    auto& callees = g_ir_closure_creators[owner];
    auto& evicted = g_ir_closure_evicted[owner];
    const auto forget_evicted = [&evicted](int64_t fid) {
        for (auto it = evicted.begin(); it != evicted.end(); ++it) {
            if (*it == fid) {
                evicted.erase(it);
                return;
            }
        }
    };
    for (int64_t fid : callees) {
        if (fid == func_id) {
            // Issue #4924: the edge is live again, so a later define drop
            // reaches it through the edge vector itself.
            forget_evicted(func_id);
            return;
        }
    }
    if (callees.size() >= kMaxClosureCreatorEdges) {
        // Issue #4924: remember the evicted callee so the define drop
        // still retires its ScalarFn slot and MustDeopts its live
        // closures instead of leaving the pre-mutate native reachable.
        const int64_t evicted_id = callees.front();
        callees.erase(callees.begin());
        bool remembered = false;
        for (const int64_t fid : evicted) {
            if (fid == evicted_id) {
                remembered = true;
                break;
            }
        }
        if (!remembered) {
            if (evicted.size() >= kMaxClosureCreatorEdges)
                evicted.erase(evicted.begin());
            evicted.push_back(evicted_id);
        }
    }
    forget_evicted(func_id);
    callees.push_back(func_id);
}
// Issue #4521: locked body of the #4418 note; defined next to the
// register publish that now calls it in-lock. Caller holds the
// g_closure_table_mtx unique.
static void note_jit_slot_installed_for_define_locked(int64_t slot, const char* name);
// Issue #4418: slot is the jit index (or stable id) just installed for
// `name`. Every live closure whose g_closure_func_ids is that slot, and
// whose own name is not `name`, MustDeopts. Name equality is the owner
// exclusion — a recycled stable id is not ownership (#3549). Takes the
// table lock only. Caller must not hold the workspace write lock.
void aura_note_jit_slot_installed_for_define(int64_t slot, const char* name) {
    if (slot < 0 || name == nullptr || name[0] == '\0')
        return;
    std::unique_lock<std::shared_mutex> lock(g_closure_table_mtx);
    note_jit_slot_installed_for_define_locked(slot, name);
}
// Issue #660 Option 1: register a function by both id AND name.
// The name is stable across modules (assigned by cache_define),
// so when the closure's func_id is invalid at runtime, the name
// is used as a cross-module identifier.
void aura_register_fn_named(const char* name, int64_t func_id, int64_t (*fn)(int64_t*, uint32_t),
                            int32_t local_count, int32_t arg_count, int32_t env_count) {
    // Issue #4521: hold the closure-table unique across the publish.
    // aura_closure_dispatch_native_checked takes the shared table lock
    // from entry through the native call; the #4418 note must set
    // MustDeopt while we still hold the unique, so a peer call in the
    // publish→note window cannot observe MustDeopt 0 and invoke the
    // restored ScalarFn. Table before workspace — the same order the
    // native drop uses when it owns both.
    std::unique_lock<std::shared_mutex> table_lock(g_closure_table_mtx, std::defer_lock);
    table_lock.lock();
    aura_lock_workspace_write();
    // Issue #4388: same refuse as aura_register_fn. Do not write the
    // pre-mutate ScalarFn back and do not clear name soft-stale.
    if (cache_hit_republish_stale_after_lock()) {
        g_cache_hit_republish.refused = 1;
        aura_unlock_workspace_write();
        return;
    }
    // Issue #4387: same staging gate as aura_register_fn. Named publish
    // (by_name + peer clear) waits for commit.
    if (aura_aot_jit_reload_staging_active()) {
        stage_jit_reload_locked(func_id, fn, local_count, arg_count, env_count, name);
        aura_unlock_workspace_write();
        return;
    }
    if (name && *name)
        register_fn_entry(func_id, fn, local_count, arg_count, env_count);
    else
        register_fn_entry(func_id, fn, local_count, arg_count, env_count);
    if (name && *name) {
        g_jit_fns_by_name[std::string(name)] = {fn, local_count, arg_count, env_count};
        // Issue #3300: successful local register for this name makes the
        // name fresh again — clear the peer-JIT soft-stale bit (owner or
        // peer register; Soft/Off zero-cost when the table is empty).
        aura_aot_clear_peer_jit_name_soft_stale(name);
    }
    // Issue #4418 note moved in-lock (#4521): MustDeopt and the foreign
    // bit are visible to dispatch before the workspace write lock drops.
    // A refused republish and a staged reload return above without
    // publishing, so they do not flag.
    if (name && *name)
        note_jit_slot_installed_for_define_locked(func_id, name);
    aura_unlock_workspace_write();
}
// Issue #4521: locked body of the #4418 note. Caller holds the
// g_closure_table_mtx unique. Resolves the just-published fn from the
// slot so the owner exclusion can be waived when the published pointer
// is still a define-dropped (pre-mutate) ScalarFn — a closure named
// exactly `name` is not the owner of a restored pre-drop fn.
static void note_jit_slot_installed_for_define_locked(int64_t slot, const char* name) {
    if (slot < 0 || name == nullptr || name[0] == '\0')
        return;
    const auto n = g_closure_func_ids.size();
    if (g_closure_must_deopt.size() < n)
        g_closure_must_deopt.resize(n, 0);
    const auto fn = jit_live_fn_for_id(slot);
    const bool owner_exclusion = !fn_is_define_dropped_locked(fn);
    for (std::size_t cid = 0; cid < n; ++cid) {
        if (cid < g_closure_freed.size() && g_closure_freed[cid] != 0)
            continue;
        if (g_closure_func_ids[cid] != slot)
            continue;
        if (owner_exclusion && cid < g_closure_names.size() && g_closure_names[cid] == name)
            continue;
        g_closure_must_deopt[cid] = 1;
        closure_slot_foreign_note_unlocked(cid);
    }
}
// Issue #4405: caller holds the workspace write lock. Fill define_name on
// unnamed staged rows from the loaded module's aot_fn_version_names[],
// which is parallel to IR func_id (the index is the func_id). A row that
// aura_note_ir_func_define already named is left
// alone. Does not write g_jit_fns_by_name and does not bump epochs.
void aura_jit_reload_staging_bind_unnamed_defines_locked(const char* const* names, unsigned len) {
    if (names == nullptr || len == 0)
        return;
    for (auto& rec : g_jit_reload_staging) {
        if (rec.named || !rec.define_name.empty())
            continue;
        if (rec.func_id < 0 || static_cast<unsigned>(rec.func_id) >= len)
            continue;
        const char* def = names[rec.func_id];
        if (def == nullptr || def[0] == '\0')
            continue;
        rec.define_name = def;
    }
}
// Issue #4387: caller holds the workspace write lock. Installs staged
// entries via register_fn_entry (not aura_register_fn) so a still-true
// staging flag cannot re-stage the publish. Does not touch
// g_aot_table_epoch. Records replaced live pointers and drops inline-cache
// entries that still hold them.
void aura_jit_reload_staging_commit_locked(void) {
    for (const auto& rec : g_jit_reload_staging) {
        const JitScalarFn old = jit_live_fn_for_id(rec.func_id);
        if (old && old != rec.entry.fn)
            note_jit_reload_replaced(old);
        if (rec.named) {
            auto it = g_jit_fns_by_name.find(rec.name);
            if (it != g_jit_fns_by_name.end() && it->second.fn && it->second.fn != rec.entry.fn)
                note_jit_reload_replaced(it->second.fn);
        }
        register_fn_entry(rec.func_id, rec.entry.fn, rec.entry.local_count, rec.entry.arg_count,
                          rec.entry.env_count);
        // Issue #4405: publish the func_id→define binding for an unnamed
        // row that actually installed a ScalarFn. register_fn_entry
        // cleared any stale binding. Named rows stay on g_jit_fns_by_name
        // only (the pointer scan already sees that pointer).
        if (!rec.named && rec.entry.fn && !rec.define_name.empty())
            g_ir_func_define_names[rec.func_id] = rec.define_name;
        if (rec.named) {
            g_jit_fns_by_name[rec.name] = rec.entry;
            aura_aot_clear_peer_jit_name_soft_stale(rec.name.c_str());
        }
    }
    for (int i = 0; i < CLOSURE_CACHE_SIZE; ++i) {
        // Intentionally unsynchronized relaxed pre-check under workspace write lock.
        if (jit_reload_replaced_holds(g_closure_cache[i].fn.load(std::memory_order_relaxed)))
            clear_closure_cache_entry(g_closure_cache[i]);
    }
    g_jit_reload_staging.clear();
}
// Issue #4387: caller holds the workspace write lock. Drops cache entries
// equal to staged (about-to-unmap) pointers. Does not write g_jit_fns.
void aura_jit_reload_staging_discard_locked(void) {
    for (const auto& rec : g_jit_reload_staging) {
        if (!rec.entry.fn)
            continue;
        for (int i = 0; i < CLOSURE_CACHE_SIZE; ++i) {
            if (g_closure_cache[i].fn.load(std::memory_order_relaxed) == rec.entry.fn)
                clear_closure_cache_entry(g_closure_cache[i]);
        }
    }
    g_jit_reload_staging.clear();
}
// Issue #4387: true when fn's object base matches a symbol in handle.
// Non-PIE mappings can report l_addr 0; anchor dli_fbase equality is the
// range check, and replaced-pointer equality is the reliable check.
static bool jit_fn_in_dl_handle(const void* fn, void* handle) noexcept {
    if (!fn || !handle)
        return false;
    Dl_info fn_info{};
    if (::dladdr(fn, &fn_info) == 0 || fn_info.dli_fbase == nullptr)
        return false;
    if (void* anchor = ::dlsym(handle, "aot_emit_version")) {
        Dl_info anchor_info{};
        if (::dladdr(anchor, &anchor_info) != 0 && anchor_info.dli_fbase != nullptr &&
            anchor_info.dli_fbase == fn_info.dli_fbase)
            return true;
    }
    struct link_map* map = nullptr;
    if (::dlinfo(handle, RTLD_DI_LINKMAP, &map) == 0 && map != nullptr && map->l_addr != 0 &&
        fn_info.dli_fbase == aura::compiler::ptr_from_bits(map->l_addr))
        return true;
    return false;
}
// Issue #4387: caller already holds the workspace write lock, or is the
// single-threaded unlocked test drain. Do not lock here — BoundaryExit's
// dtor and production_remount already hold it (not recursive).
void aura_jit_drop_so_before_dlclose_unlocked(void* handle) {
    auto drop_fn = [&](JitScalarFn fn) {
        if (!fn)
            return false;
        if (jit_reload_replaced_holds(fn))
            return true;
        return jit_fn_in_dl_handle(aura::compiler::void_from_fn(fn), handle);
    };
    for (int i = 0; i < CLOSURE_CACHE_SIZE; ++i) {
        if (drop_fn(g_closure_cache[i].fn.load(std::memory_order_relaxed)))
            clear_closure_cache_entry(g_closure_cache[i]);
    }
    for (int slot_i = 0; slot_i < kJitPrimaryFnSlots; ++slot_i) {
        if (!drop_fn(g_jit_fns[slot_i].fn))
            continue;
        g_jit_fns[slot_i] = {nullptr, 0, 0, 0};
        // Issue #4405: the mapping is going away. Drop the func_id→define
        // binding with the slot so a later publish is not retired by the
        // unmapped define's name.
        g_ir_func_define_names.erase(slot_i);
    }
    for (auto it = g_jit_fns_overflow.begin(); it != g_jit_fns_overflow.end();) {
        if (drop_fn(it->second.fn)) {
            g_ir_func_define_names.erase(it->first);
            it = g_jit_fns_overflow.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = g_jit_fns_by_name.begin(); it != g_jit_fns_by_name.end();) {
        if (drop_fn(it->second.fn))
            it = g_jit_fns_by_name.erase(it);
        else
            ++it;
    }
}
void aura_jit_replaced_fns_clear_unlocked(void) {
    g_jit_reload_replaced.clear();
}
// Issue #4387: test reader. No query key.
std::int64_t aura_jit_fn_ptr_for_test(std::int64_t func_id) {
    return aura::compiler::i64_from_fn(jit_live_fn_for_id(func_id));
}
// Issue #660 Option 1: runtime-side lookup by name (fallback when
// func_id lookup fails). Returns the function pointer or 0 if not
// registered.
int64_t aura_lookup_fn_by_name(const char* name, int64_t* out_local_count, int64_t* out_arg_count,
                               int64_t* out_env_count) {
    if (!name || !*name)
        return 0;
    aura_lock_workspace_read();
    auto it = g_jit_fns_by_name.find(name);
    if (it == g_jit_fns_by_name.end()) {
        aura_unlock_workspace_read();
        return 0;
    }
    int64_t fn = aura::compiler::i64_from_fn(it->second.fn);
    if (out_local_count)
        *out_local_count = it->second.local_count;
    if (out_arg_count)
        *out_arg_count = it->second.arg_count;
    if (out_env_count)
        *out_env_count = it->second.env_count;
    aura_unlock_workspace_read();
    return fn;
}
// Issue #4083: name or name# (same prefix rule as invalidate_prefix).
static bool jit_key_matches_define(std::string_view key, std::string_view name) noexcept {
    if (name.empty() || key.size() < name.size())
        return false;
    if (key.compare(0, name.size(), name) != 0)
        return false;
    return key.size() == name.size() || key[name.size()] == '#';
}
// Issue #4648: the func_ids of the nested lambdas a define owns. The
// JIT publishes the (creator, callee) edge at every MakeClosure site
// (aura_note_ir_func_owner), so the define whose body creates a closure
// owns the closure's body. Level 1: the creators whose name is the
// define (or define#...). Level 2+: the creators named by a retired
// nested lambda's own symbol name -- the binding the #4405 walk reads
// (and erases) below.
// Issue #4924: append one creator's closure-body func_ids -- the live
// edge vector plus the edges the 32-edge cap evicted. Caller holds
// g_ir_closure_creators_mtx.
static void append_closure_creator_func_ids_locked(const std::string& creator,
                                                   std::vector<int64_t>& out,
                                                   std::unordered_set<int64_t>& seen_ids) {
    const auto cit = g_ir_closure_creators.find(creator);
    if (cit != g_ir_closure_creators.end()) {
        for (int64_t fid : cit->second) {
            if (seen_ids.insert(fid).second)
                out.push_back(fid);
        }
    }
    const auto eit = g_ir_closure_evicted.find(creator);
    if (eit != g_ir_closure_evicted.end()) {
        for (int64_t fid : eit->second) {
            if (seen_ids.insert(fid).second)
                out.push_back(fid);
        }
    }
}
static std::vector<int64_t> collect_nested_lambda_func_ids_locked(std::string_view name) {
    std::vector<int64_t> out;
    std::unordered_set<int64_t> seen_ids;
    {
        std::scoped_lock lock(g_ir_closure_creators_mtx);
        for (const auto& entry : g_ir_closure_creators) {
            if (!jit_key_matches_define(entry.first, name))
                continue;
            append_closure_creator_func_ids_locked(entry.first, out, seen_ids);
        }
        // Issue #4924: the matching owners' evicted marks were merged
        // above, and this drop retires those func_ids now. Drop the marks
        // so a re-compiled define does not re-merge retired ids.
        for (auto it = g_ir_closure_evicted.begin(); it != g_ir_closure_evicted.end();) {
            if (jit_key_matches_define(it->first, name))
                it = g_ir_closure_evicted.erase(it);
            else
                ++it;
        }
    }
    // Transitive: a nested lambda's own nested lambdas are created by
    // the nested lambda, whose symbol name is the binding the #4405
    // walk reads. out grows while it is walked (BFS).
    for (std::size_t i = 0; i < out.size(); ++i) {
        const auto bind = g_ir_func_define_names.find(out[i]);
        if (bind == g_ir_func_define_names.end() || bind->second.empty())
            continue;
        std::scoped_lock lock(g_ir_closure_creators_mtx);
        append_closure_creator_func_ids_locked(bind->second, out, seen_ids);
    }
    return out;
}
// Issue #4083: partial relower removes the ORC tracker, so deopt_pending
// cannot stick and the closure fast path would keep calling the old
// ScalarFn. Drop name / name# rows, primary and overflow slots that hold
// those pointers, and closure-cache entries that would jump to them.
// Caller may already hold workspace unique (MutationBoundaryGuard). That
// mutex is not recursive, and dispatch takes g_closure_table_mtx before
// workspace — do not re-lock either when the guard is already held.
static void drop_jit_fn_native_for_define_locked(std::string_view name) {
    using Fn = int64_t (*)(int64_t*, uint32_t);
    std::vector<Fn> dropped;
    auto note = [&](Fn fn) {
        if (!fn)
            return;
        for (Fn p : dropped) {
            if (p == fn)
                return;
        }
        dropped.push_back(fn);
    };
    auto holds = [&](Fn fn) {
        if (!fn)
            return false;
        for (Fn p : dropped) {
            if (p == fn)
                return true;
        }
        return false;
    };
    for (auto it = g_jit_fns_by_name.begin(); it != g_jit_fns_by_name.end();) {
        if (jit_key_matches_define(it->first, name)) {
            note(it->second.fn);
            it = g_jit_fns_by_name.erase(it);
        } else {
            ++it;
        }
    }
    const auto nclos = g_closure_names.size();
    for (std::size_t cid = 0; cid < nclos; ++cid) {
        if (g_closure_names[cid].empty() || !jit_key_matches_define(g_closure_names[cid], name))
            continue;
        if (cid < g_closure_func_ids.size()) {
            const auto fid = g_closure_func_ids[cid];
            if (jit_id_in_primary(fid)) {
                note(g_jit_fns[fid].fn);
                g_jit_fns[fid] = {nullptr, 0, 0, 0};
            } else if (fid >= kJitPrimaryFnSlots) {
                auto oit = g_jit_fns_overflow.find(fid);
                if (oit != g_jit_fns_overflow.end()) {
                    note(oit->second.fn);
                    g_jit_fns_overflow.erase(oit);
                }
            }
            // Issue #4148: dropping the ScalarFn left live name-matching
            // closures with only a null fn — under owner-scoped hard
            // invalidate (C-bridge + table frozen, dual-fresh green,
            // #2841/#2951/#3605) leave-native depended on the null slot
            // alone until a remount/reemit restored a pointer. Peer shape
            // (#2503 remount-fail / #3060 drain): MustDeopt=1 so the next
            // aura_closure_call force-deopts even if a stale fn pointer
            // were hypothetically restored. Clear stays the remount-heal
            // dual-fresh SSOT (#2128); Soft BFS / partial-relower callers
            // get the fail-closed set (no matching live cids = empty walk,
            // zero extra work). Same jit_key_matches_define predicate —
            // no second closure table.
            if (g_closure_must_deopt.size() <= cid)
                g_closure_must_deopt.resize(g_closure_func_ids.size(), 0);
            g_closure_must_deopt[cid] = 1;
        }
        invalidate_closure_cache_for(static_cast<int64_t>(cid));
    }
    // Issue #4405: func_id-only ScalarFn (AOT constructor / unnamed
    // commit) is not in g_jit_fns_by_name, and the closure's name is
    // empty so the walk above continues. The IR func_id was bound to
    // this define at note / unnamed commit. Note that pointer so the
    // scan below clears every slot and cache entry that still holds
    // it, clear the g_jit_fns slot the closure calls, and MustDeopt
    // only cids whose g_closure_func_ids equal that id. Does not raise
    // deopt_pending_count and does not bump table / C-bridge / defuse.
    std::vector<int64_t> func_only_ids;
    for (const auto& [fid, def] : g_ir_func_define_names) {
        if (jit_key_matches_define(def, name))
            func_only_ids.push_back(fid);
    }
    // Issue #4648: the nested lambdas this define owns. A nested
    // lambda's body is compiled under its own symbol name
    // ("__lambda__#<id>"), so the by-name walk above (define /
    // define#...) and this func-id walk (the binding is the lambda's
    // own name) both miss it, and the live closure is unnamed -- the
    // name walk does not MustDeopt it. The JIT publishes the
    // (creator, callee) edge at the MakeClosure site, so the define
    // whose body creates the closure owns the closure's body: merge
    // those func_ids here and the block below drops their ScalarFn
    // slot, erases their binding and MustDeopts the closures that
    // index them. The define's own name / name# drop is unchanged.
    for (int64_t fid : collect_nested_lambda_func_ids_locked(name)) {
        bool dup = false;
        for (int64_t have : func_only_ids) {
            if (have == fid) {
                dup = true;
                break;
            }
        }
        if (!dup)
            func_only_ids.push_back(fid);
    }
    for (int64_t fid : func_only_ids) {
        note(jit_live_fn_for_id(fid));
        if (jit_id_in_primary(fid))
            g_jit_fns[fid] = {nullptr, 0, 0, 0};
        else if (fid >= kJitPrimaryFnSlots)
            g_jit_fns_overflow.erase(fid);
        g_ir_func_define_names.erase(fid);
    }
    if (!func_only_ids.empty()) {
        const auto nids = g_closure_func_ids.size();
        for (std::size_t cid = 0; cid < nids; ++cid) {
            const auto cf = g_closure_func_ids[cid];
            bool hit = false;
            for (int64_t fid : func_only_ids) {
                if (cf == fid) {
                    hit = true;
                    break;
                }
            }
            if (!hit)
                continue;
            if (g_closure_must_deopt.size() <= cid)
                g_closure_must_deopt.resize(g_closure_func_ids.size(), 0);
            g_closure_must_deopt[cid] = 1;
            invalidate_closure_cache_for(static_cast<int64_t>(cid));
        }
    }
    for (auto& slot : g_jit_fns) {
        if (holds(slot.fn))
            slot = {nullptr, 0, 0, 0};
    }
    for (auto it = g_jit_fns_overflow.begin(); it != g_jit_fns_overflow.end();) {
        if (holds(it->second.fn))
            it = g_jit_fns_overflow.erase(it);
        else
            ++it;
    }
    for (auto it = g_jit_fns_by_name.begin(); it != g_jit_fns_by_name.end();) {
        if (holds(it->second.fn))
            it = g_jit_fns_by_name.erase(it);
        else
            ++it;
    }
    for (int i = 0; i < CLOSURE_CACHE_SIZE; ++i) {
        if (holds(g_closure_cache[i].fn.load(std::memory_order_relaxed)))
            clear_closure_cache_entry(g_closure_cache[i]);
    }
    // Issue #4521: record the removed ScalarFn pointers. A later publish
    // of one of these is the pre-mutate restore — the #4418 owner
    // exclusion is waived for it and the quiet residual tick keeps
    // MustDeopt while it sits in a slot.
    note_define_dropped_fns_locked(dropped);
    // Issue #4388: publishers that sampled this generation before the
    // drop must not write the cleared ScalarFn back.
    g_jit_define_drop_gen.fetch_add(1, std::memory_order_release);
}
// Issue #4709: per-thread ownership of the compiler's IR cache gate.
// The gate is a recursive_mutex owned by CompilerService; these hooks let
// the native drop below park it (release every level, re-take it) so this
// thread never waits for the workspace write lock while holding the gate.
// That nesting (gate -> workspace here vs workspace -> gate in
// eval-current) is the workspace_mtx_ <-> ir_cache_gate_ ABBA.
namespace {
    struct IrGateHold {
        std::recursive_mutex* mutex = nullptr;
        int depth = 0;
        int parked = 0;
    };
    constexpr int kIrGateSlots = 4;
    struct IrGateTls {
        IrGateHold slots[kIrGateSlots];
    };
    IrGateTls& ir_gate_tls() {
        thread_local IrGateTls tls;
        return tls;
    }
    // Opt-in per scope: only paths that know they may hold the gate without
    // the workspace (the #4709 cascade re-lower success arm) park it. Other
    // drop callers may hold references into gate-protected containers across
    // the drop, so they keep the historical behaviour.
    bool& ir_gate_park_scope() {
        thread_local bool allow = false;
        return allow;
    }
    IrGateHold* ir_gate_slot(std::recursive_mutex* mutex) {
        if (mutex == nullptr)
            return nullptr;
        for (auto& slot : ir_gate_tls().slots) {
            if (slot.mutex == mutex)
                return &slot;
        }
        return nullptr;
    }
} // namespace
extern "C" bool aura_jit_drop_park_scope(bool enable) noexcept {
    bool& allow = ir_gate_park_scope();
    const bool prev = allow;
    allow = enable;
    return prev;
}
extern "C" void aura_ir_gate_note_acquire(std::recursive_mutex* mutex) noexcept {
    if (mutex == nullptr)
        return;
    if (auto* slot = ir_gate_slot(mutex)) {
        ++slot->depth;
        return;
    }
    for (auto& slot : ir_gate_tls().slots) {
        if (slot.mutex == nullptr) {
            slot.mutex = mutex;
            slot.depth = 1;
            slot.parked = 0;
            return;
        }
    }
}
extern "C" void aura_ir_gate_note_release(std::recursive_mutex* mutex) noexcept {
    auto* slot = ir_gate_slot(mutex);
    if (slot == nullptr || slot->depth <= 0)
        return;
    if (--slot->depth == 0 && slot->parked == 0) {
        slot->mutex = nullptr;
    }
}
// Release every level this thread holds of every gate, remembering the
// depths. Returns the total number released (0 when no gate is held).
extern "C" int aura_ir_gate_park() noexcept {
    int released = 0;
    for (auto& slot : ir_gate_tls().slots) {
        if (slot.mutex == nullptr || slot.depth <= 0)
            continue;
        for (int level = 0; level < slot.depth; ++level)
            slot.mutex->unlock();
        slot.parked = slot.depth;
        slot.depth = 0;
        released += slot.parked;
    }
    return released;
}
// Re-take what park released. Levels acquired again while parked are kept.
extern "C" void aura_ir_gate_unpark() noexcept {
    for (auto& slot : ir_gate_tls().slots) {
        if (slot.mutex == nullptr || slot.parked <= 0)
            continue;
        for (int level = 0; level < slot.parked; ++level)
            slot.mutex->lock();
        slot.depth += slot.parked;
        slot.parked = 0;
    }
}
namespace {
    // Issue #4709: park the IR gate for the native drop, then unpark it after
    // the table/workspace locks are released (declaration order makes unpark
    // the last destructor to run). Park is opt-in per scope.
    struct DropParkGuard {
        int released = 0;
        DropParkGuard()
            : released(ir_gate_park_scope() ? aura_ir_gate_park() : 0) {}
        DropParkGuard(const DropParkGuard&) = delete;
        DropParkGuard& operator=(const DropParkGuard&) = delete;
        DropParkGuard(DropParkGuard&&) = delete;
        DropParkGuard& operator=(DropParkGuard&&) = delete;
        ~DropParkGuard() {
            if (released > 0)
                aura_ir_gate_unpark();
        }
    };
} // namespace
extern "C" void aura_drop_jit_fn_native_for_define(const char* name) {
    if (!name || name[0] == '\0')
        return;
    const bool ws_held =
        aura::compiler::lock_order::is_held(aura::compiler::lock_order::Level::Workspace);
    if (ws_held) {
        drop_jit_fn_native_for_define_locked(name);
        return;
    }
    // Issue #4709: never wait for the workspace write lock while owning
    // the IR cache gate.
    DropParkGuard park_guard;
    std::unique_lock<std::shared_mutex> tlock(g_closure_table_mtx);
    aura_lock_workspace_write();
    struct WorkspaceUnlock {
        WorkspaceUnlock() = default;
        WorkspaceUnlock(const WorkspaceUnlock&) = delete;
        WorkspaceUnlock& operator=(const WorkspaceUnlock&) = delete;
        WorkspaceUnlock(WorkspaceUnlock&&) = delete;
        WorkspaceUnlock& operator=(WorkspaceUnlock&&) = delete;
        ~WorkspaceUnlock() { aura_unlock_workspace_write(); }
    } ws_unlock;
    drop_jit_fn_native_for_define_locked(name);
}
// Issue #3441: #3412 only gated the slow named arm. Fast-path cache +
// unnamed/sid==0 still dispatched a warm pre-mutate pointer under
// production Defer. Same leave-native decision, no new query key:
//   named     → aura_jit_is_deopt_pending(name)  (#3412 table)
//   unnamed   → aura_jit_deopt_pending_count()!=0 (same table; Soft is 0)
// Issue #3572: unnamed process-global count is the fail-closed BACKSTOP
// when the last table bump was process-wide — workspace IR + JIT fn
// cache are shared, so a per-owner filter would UNDER-invalidate.
// Issue #3977: production owner-scoped hard invalidate already armed
// #3300/#3750 name/slot bits + MustDeopt + #3323 overflow; unnamed
// must NOT leave native solely because deopt_pending_count>0 (peer
// pure-anon availability). Soft: count is 0 — one load (AC4).
[[nodiscard]] static bool closure_call_deopt_pending_leave_native_(size_t cid) noexcept {
    if (cid < g_closure_names.size() && !g_closure_names[cid].empty())
        return aura_jit_is_deopt_pending(g_closure_names[cid].c_str()) != 0;
    // Issue #3441: unnamed arm consults the shared #3412 table count.
    // Issue #3572: process-global count is the fail-closed backstop —
    // workspace IR + JIT fn cache are shared, so a per-owner filter would
    // UNDER-invalidate. Soft / idle: count is 0 — one load.
    const auto pending = aura_jit_deopt_pending_count();
    if (pending == 0)
        return false;
    // Issue #3977 skipped the unnamed count under a production
    // owner-scoped last bump (#3300/#3750 name/slot bits + MustDeopt +
    // #3323 overflow were assumed to carry that face).
    // Issue #4340: for an UNNAMED closure that assumption is empty —
    // #4148 needs a name match (none), the empty-name drop walk never
    // runs (MustDeopt never armed, the g_jit_fns pointer stays warm),
    // the remount tick budget-skips before enqueue, and #3060 force-leave
    // needs a non-empty background queue the skip keeps empty. The
    // pending count is the only live signal, so it IS the gate:
    // fail-closed leave-native while any storm is active (owner-scoped
    // included). Transient — quiet BoundaryExit remount may heal after
    // the storm drains. The #3977 NAMED peer-count skip (the per-name
    // table above) is untouched.
    return true;
}
// Issue #3951: owner-thread hold-budget fail-closed (strong in
// evaluator_fiber_mutation.cpp; weak 0 in fiber_bridge / stubs).
extern "C" int aura_evaluator_try_hold_budget_fail_closed_at_safepoint() noexcept;
// Issue #3988: opcode-stride / force-safepoint poll (same TU as 3951).
extern "C" int aura_jit_poll_hold_budget_safepoint() noexcept;
// Issue #3946: RAII token for the #3210 / #3857 temp-canary inventory.
// Held around the native invoke inside aura_closure_dispatch_native_checked
// so auto-arm / RegionExclusive live_compact(Moving) soft-gates while the
// call is live. Soft / !Moving: note is a no-op. Not a second pin registry.
// Issue #3973: the stack token is the #3857 entry-gate PRESENCE BIT only —
// it is never a this_window_remap key, so as the sole #3055 stale evidence
// it left a native that raced past the entry gate holding densify-old env
// on a green window (late drain + stale scan had nothing real to see →
// UAF). The ctor now also notes THIS invoke's arena-tracked live ptrs: the
// closure's captured env cell values — the same int64 bit patterns
// remount_capture_cells_via_densify_ (#2297) rewrites and the #3972 remap
// arm consults, same "non-pointer values never hit the map" ambiguity.
// Same shape as TW apply_closure (cl_copy.flat / cl_copy.pool noted via
// TemporaryMovingLivePtrCanary). Slots XOR canary (#3368): JIT env cells
// are NOT in the #3647 slot family (only evaluator-side cl.flat / cl.pool
// / modules_ are), so the cell values have no rewrite cover — the canary
// is their only observe channel and cannot false-positive a successful
// rewrite. Bound addresses are snapshotted before the native call.
// Issue #4567 drops the shared table lock across that call so
// MakeClosure can take the unique lock; the dtor still runs after the
// shared lock is reacquired and unnotes these snapshots, not a re-walk.
// Issue #4124: the cell notes go through the #4066 bind contract —
// aura_bind_temporary_moving_live_ptr_any_arena takes the #3210 inventory
// mutex, resolves the cell through every live arena's last_object_remap_,
// and notes the BOUND address. A raw note after a relocate would pin a
// densify-old address in the inventory and keep it on this frame (the
// late drain does not re-resolve it — UAF). The dtor unnotes exactly the
// stored bound addresses (bound_inline / bound_spill): re-walking the
// cells could not mirror the notes, because bind may have remapped
// old→new while the cell still holds the densify-old value. Soft /
// !Moving: the bridge returns nullptr without locking — one flag load
// per cell, same zero-cost posture as before.
namespace {
    struct NativeMovingCanary {
        static constexpr size_t kInlineBoundCap = 32;
        void* p;
        size_t cid;
        size_t bound_n = 0;
        void* bound_inline[kInlineBoundCap];
        std::vector<void*> bound_spill;
        // Issue #4328: raw cell value -> bound (post-chase) address. The
        // dispatch env copy must deref the BOUND payload, not the raw cell:
        // a Moving relocate publishes last_object_remap_ without rewriting
        // every env cell, so a cell can still hold the densify-old key
        // while the payload lives at the new address. bind's guarded chase
        // (#4124) resolves old->new under the inventory mutex; the ctor
        // walk already chased every non-zero cell, so the copy reuses that
        // result instead of derefing the stale key. Empty under Soft / Off
        // (bind notes nothing) — raw passthrough, zero extra.
        std::unordered_map<int64_t, void*> bound_by_cell;
        explicit NativeMovingCanary(size_t cid_)
            : p(this)
            , cid(cid_) {
            aura_note_temporary_moving_live_ptr(p); // #3857 entry-gate presence bit
            walk_env_cells_();
        }
        NativeMovingCanary(const NativeMovingCanary&) = delete;
        NativeMovingCanary& operator=(const NativeMovingCanary&) = delete;
        NativeMovingCanary(NativeMovingCanary&&) = delete;
        NativeMovingCanary& operator=(NativeMovingCanary&&) = delete;
        ~NativeMovingCanary() noexcept {
            aura_unnote_temporary_moving_live_ptr(p);
            // #4124: unnote the BOUND addresses the ctor stored, not the
            // densify-old cell values (bind may have remapped old→new).
            for (size_t i = 0; i < bound_n; ++i)
                aura_unnote_temporary_moving_live_ptr(bound_inline[i]);
            for (void* b : bound_spill)
                aura_unnote_temporary_moving_live_ptr(b);
        }
        void note_bound_(void* cell) noexcept {
            void* b = aura_bind_temporary_moving_live_ptr_any_arena(cell);
            if (!b)
                return; // Soft / Off / null cell: bridge notes nothing
            bound_by_cell.emplace(aura::compiler::i64_from_ptr(cell), b);
            if (bound_n < kInlineBoundCap)
                bound_inline[bound_n++] = b;
            else
                bound_spill.push_back(b);
        }
        // Issue #4328: rewrite a raw env cell to its bound address before
        // it lands in the native's locals frame (tree-walk apply writes its
        // cl_copy back from the bind return; the JIT copy now does the
        // same). Unmapped cells (zero / Soft / Off / heap-non-arena) pass
        // through unchanged.
        [[nodiscard]] int64_t rewrite_cell(int64_t raw) const noexcept {
            if (raw == 0 || bound_by_cell.empty())
                return raw;
            const auto it = bound_by_cell.find(raw);
            if (it == bound_by_cell.end())
                return raw;
            return aura::compiler::i64_from_ptr(it->second);
        }
        // Issue #4124: note-only walk — the dtor unnotes the stored bound
        // addresses above (bind may have remapped, so the cells no longer
        // mirror what the inventory holds).
        void walk_env_cells_() noexcept {
            const bool is_arena = cid < g_closure_is_arena.size() && g_closure_is_arena[cid] != 0;
            if (is_arena && cid < g_arena_closure_envs.size() && g_arena_closure_envs[cid]) {
                // Issue #1302: bound by the recorded freeable-env size.
                const size_t asz =
                    cid < g_arena_closure_env_sizes.size() ? g_arena_closure_env_sizes[cid] : 0;
                const int64_t* env = g_arena_closure_envs[cid];
                for (size_t i = 0; i < asz; ++i) {
                    if (env[i] == 0)
                        continue;
                    note_bound_(aura::compiler::ptr_from_i64(env[i]));
                }
                return;
            }
            if (cid < g_closure_envs.size()) {
                for (const int64_t cell : g_closure_envs[cid]) {
                    if (cell == 0)
                        continue;
                    note_bound_(aura::compiler::ptr_from_i64(cell));
                }
            }
        }
    };
} // namespace
// Issue #3635: blessed entry — the ONLY legal anon (sid==0 / unnamed)
// closure native-dispatch path. Owns the complete call-time transaction:
// freed refuse (#1361/#3021), MustDeopt consume TOCTOU (#2128/#2472),
// cow_gen primary (#2547), dual-fresh (#1508/#2371), env_gen primary
// (#3504), linear ownership (#2129), peer soft-stale (#3300/#3514),
// last-look MustDeopt (#3323), fast-path inline cache (#1707) +
// deopt_pending consult (#3441), named gate (#3412), native invoke +
// cache write (#1305/#1707). Future dispatch surfaces MUST route through
// this entry: direct g_closure_func_ids reads / native fn-ptr invocation
// outside this table TU fail scripts/coverage_closure_dispatch_entry.py
// (gate; per-line "#3635-allow-direct" annotation opt-out).
// Issue #4451: leave-native refuses return fixnum 0. Stamp the #4084
// sentinel first so a JIT caller can leave native too. A real native
// result of 0 does not come through here. Defined above the entry so
// source-cite windows that start at the function stay on the prologue.
static int64_t closure_dispatch_leave_native() noexcept {
    aura_jit_note_prologue_deopt_sentinel();
    return 0;
}
// Issue #4601: closure id of the innermost native activation on this
// thread. dispatch_native_checked sets it around the native invoke
// (save/restore so nesting is exact); a JIT activation reads it once at
// body entry and takes the direct self-call path when the callee word is
// its own id. Never written by AOT code, where a miss just keeps the
// generic aura_closure_call lowering.
inline thread_local int64_t g_native_self_id = -1;
extern "C" int64_t aura_jit_native_self_id() noexcept {
    return g_native_self_id;
}
// Issue #4682 (6b): the service-side native tier enters a JIT'd define
// body without going through aura_closure_call. It publishes the
// define's closure word here (save/restore, same contract as the
// dispatch above) so the body's direct self-call (#4601) recognises its
// own recursion. Returns the previous value.
extern "C" int64_t aura_jit_exchange_native_self_id(int64_t id) noexcept {
    const int64_t prev = g_native_self_id;
    g_native_self_id = id;
    return prev;
}
// Issue #4601: cell-heap write epoch. Every g_cell_heap mutation bumps it
// under the workspace write lock; the JIT reads it (acquire) before and
// after a hoisted env-cell read and only reuses the cached value when the
// word is unchanged. A stale cache therefore falls back to aura_cell_get
// (lock + bounds + tenant gate) instead of observing an old slot.
extern "C" {
alignas(::aura::scale::kBits64) inline std::uint64_t aura_cell_heap_epoch = 1;
}
static inline void note_cell_heap_write_() noexcept {
    __atomic_add_fetch(&aura_cell_heap_epoch, 1, __ATOMIC_RELEASE);
}
// Issue #6181: compact helper keeps the dispatch entry's source windows stable.
static bool tw_closure_bridge(int64_t closure_id, int64_t* args, int64_t argc, int64_t* out) {
    if (out == nullptr || aura_jit_call_tw_closure == nullptr || closure_id < 0 ||
        !aura::compiler::types::is_ref(closure_id) ||
        aura::compiler::types::ref_type(closure_id) != aura::compiler::types::RefClosure ||
        is_ir_bridge_closure(closure_id) ||
        aura::compiler::types::is_ffi_closure_id(aura::compiler::types::ref_index(closure_id)) ||
        aura::compiler::types::is_jit_closure_id(aura::compiler::types::ref_index(closure_id)))
        return false;
    const auto n = argc > 0 ? static_cast<std::int32_t>(argc) : 0;
    const int tw_rc = aura_jit_call_tw_closure(closure_id, args, n, out);
    if (tw_rc == 1)
        return true;
    if (tw_rc == 0) {
        // Issue #6191: not a live evaluator closure (raw native slot id that
        // happens to carry the RefClosure bits, e.g. 5): let legacy dispatch
        // handle the raw slot.
        return false;
    }
    // Issue #6190: a TW closure apply that refused (stale workspace epoch,
    // forced deopt, ...) must leave native, not fall through to the legacy
    // "return callee word" miss path. The interpreter reloads the live cell
    // (or reports the real diagnostic) instead of returning a closure word.
    *out = closure_dispatch_leave_native();
    return true;
}
extern "C" int64_t aura_closure_dispatch_native_checked(int64_t closure_id, int64_t* args,
                                                        int64_t argc) {
    // Issue #4451: a prior direct refuse must not poison the next call.
    aura_jit_clear_prologue_deopt_sentinel();
    // Issue #5717: direct native FFI closure dispatch (c-func procedures).
    // FFI closure ids carry kFFIClosureIdHighBit (bit 49), distinct from both
    // native closure slots and IR-bridge closures (bit 48). Hot Int/Float/String
    // calls run lock-free straight to the C symbol; Opaque/Handle/error cases
    // route through aura_jit_call_ffi_closure without leaving native.
    if (closure_id >= 0 && aura::compiler::types::is_ref(closure_id) &&
        aura::compiler::types::ref_type(closure_id) == aura::compiler::types::RefClosure &&
        aura::compiler::types::is_ffi_closure_id(aura::compiler::types::ref_index(closure_id))) {
        std::int64_t ffi_out = 0;
        const auto fidx = aura::compiler::types::ffi_closure_id_index(
            aura::compiler::types::ref_index(closure_id));
        const auto ffi_argc = argc > 0 ? static_cast<std::int32_t>(argc) : 0;
        if (jit_ffi_fast_invoke(fidx, args, ffi_argc, &ffi_out))
            return ffi_out;
        if (aura_jit_call_ffi_closure != nullptr &&
            aura_jit_call_ffi_closure(fidx, args, ffi_argc, &ffi_out) != 0)
            return ffi_out;
        return closure_dispatch_leave_native();
    }
    {
        std::int64_t tw_out = 0;
        if (tw_closure_bridge(closure_id, args, argc, &tw_out))
            return tw_out;
    }
    // Issue #5640: an IR closure riding an OSR handoff has no row in the
    // native closure table; run it on the interpreter that minted it.
    if (is_ir_bridge_closure(closure_id)) {
        std::vector<std::int64_t> bridged;
        const std::int64_t* argv = args;
        const auto uargc = argc > 0 ? static_cast<std::uint32_t>(argc) : 0u;
        if (uargc != 0 && args != nullptr) {
            bridged.resize(uargc);
            for (std::uint32_t i = 0; i < uargc; ++i) {
                // args is a pointer of length uargc, not a compile-time array.
                // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
                bridged[i] = unbase_ir_cell_in(args[i]);
            }
            argv = bridged.data();
        }
        std::int64_t out = 0;
        if (aura_ir_bridge_call_closure != nullptr &&
            aura_ir_bridge_call_closure(aura::compiler::types::ref_index(closure_id) &
                                            kIrBridgeIndexMask,
                                        argv, uargc, &out) != 0)
            return rebase_ir_cell_out(out);
        return closure_dispatch_leave_native();
    }
    // Issue #6360: decode the raw native closure table index while keeping
    // closure_id as the tagged word for the out-of-range echo and the #4636
    // self-cycle guard (closure_id == g_native_self_id).
    const int64_t raw_slot = decode_jit_closure_id(closure_id);
    // Issues #6338/#6330: pin before resolving any native closure pointer.
    const AuraJitHostCodeGuard host_code_guard;
    // Issue #157 Phase 2 + #1361: shared table lock (always) + workspace read.
    std::shared_lock<std::shared_mutex> tlock(g_closure_table_mtx);
    aura_lock_workspace_read();
    if (raw_slot < 0 || static_cast<size_t>(raw_slot) >= g_closure_func_ids.size()) {
        aura_unlock_workspace_read();
        // Issue #4606: a RefPrimitive-tagged callee word — (slot <<
        // kRefPoolShift) | (RefPrimitive << kRefTypeShift) | kRefLowTag, e.g.
        // string?/getenv/eqv?/memv/fiber:join/channel:recv/monotonic-ms loaded
        // from a global or define cell — is never a closure id, so it lands
        // here. The pre-#4606 fallthrough echoed the raw word back ("return
        // callee_val for non-callable"), so every --jit branch on the result
        // of such a prim call read a prim reference (3733 for string?) instead
        // of #f and took the wrong arm. The stale echo contract predates both
        // the IR interpreter's primitive-dispatch OpCall arm (#1676/#3834:
        // invoke_prim_with_telemetry through context_.primitives) and #4478's
        // raise-for-non-callable. Refuse instead (the same leave-native shape
        // as the freed-closure arm): the #4084 prologue sentinel makes the
        // driver return nullopt and re-run the restored IR, where the
        // interpreter's is_primitive arm executes the identical OpCall and
        // produces the eval-identical tagged result. Unlock before arming —
        // the resumed interpreter runs arbitrary evaluator code under its own
        // locks, none of which may nest inside g_closure_table_mtx.
        if (closure_id >= 0 && aura::compiler::types::is_ref(closure_id) &&
            aura::compiler::types::ref_type(closure_id) == aura::compiler::types::RefPrimitive) {
            // Issue #5640: dispatch the primitive instead of unwinding the
            // native frame. The out-of-range guard above means this word is
            // not a live closure id, so the RefPrimitive tag is unambiguous
            // here; the primitive slot index is the ref payload.
            // The helper runs evaluator code (allocation/GC/free), which may
            // take g_closure_table_mtx exclusively; drop the shared lock first.
            tlock.unlock();
            std::int64_t prim_out = 0;
            const auto prim_slot =
                static_cast<std::int64_t>(aura::compiler::types::ref_index(closure_id));
            const auto prim_argc = argc > 0 ? static_cast<std::int32_t>(argc) : 0;
            if (aura_jit_call_primitive_slot != nullptr &&
                aura_jit_call_primitive_slot(prim_slot, args, prim_argc, &prim_out))
                return prim_out;
            return closure_dispatch_leave_native();
        }
        return closure_id; /* match IRInterpreter: return callee_val for non-callable */
    }
    // Issue #4636: the native-dispatch cycle guard. A JIT'd frame calls a
    // callee word that is NOT a closure -- the lowering's historical
    // "unresolved reference" encoding 0, a fixnum, any other non-closure
    // value -- and the word happens to name a LIVE closure slot (slot 0
    // is the first closure the process allocates). The dispatch then
    // invokes that closure, whose body calls the same word again, and the
    // cycle never terminates: unbounded native recursion, stack overflow,
    // SIGSEGV. This is the closure-0 -> top-level -> prologue cycle.
    //
    // The guard is an exact cycle predicate, not a depth counter: the
    // callee is refused only when it names the closure that is ALREADY
    // the innermost native activation on this thread (g_native_self_id,
    // published around the native invoke by #4601). Re-entering the
    // innermost activation IS the cycle; the first (legitimate) call into
    // it is untouched, and a mutual recursion (f -> g -> f) never
    // re-enters the innermost activation, so it is not refused. A direct
    // self-recursion never reaches the dispatch at all -- the JIT lowers
    // it to the direct native self-call (#4601's l1_self_call).
    //
    // Refuse with the established leave-native shape (the #4084 prologue
    // sentinel + fixnum 0, the freed-closure arm's shape): the JIT'd
    // frame unwinds, the driver re-runs the restored IR in the
    // interpreter, and the interpreter raises the canonical
    // "cannot call: <name>" diagnostic for the non-callable -- the same
    // diagnostic, location and exit status as eval.
    if (closure_id == g_native_self_id) {
        aura_unlock_workspace_read();
        return closure_dispatch_leave_native();
    }
    const int64_t self_word = closure_id;
    closure_id = raw_slot;
    // Issue #1361 / #3021: refuse to call a freed closure (apply/use-site
    // protocol — same skip as scan_skip_freed; no Guard on Soft).
    {
        size_t cid = static_cast<size_t>(closure_id);
        if (cid < g_closure_freed.size() && g_closure_freed[cid] != 0) {
            // Issue #2128: flag on a freed slot is a fail path (cannot deopt).
            if (cid < g_closure_must_deopt.size() && g_closure_must_deopt[cid] != 0)
                aura_bump_must_deopt_force_deopt_fail_total(1);
            aura_unlock_workspace_read();
            return closure_dispatch_leave_native();
        }
    }
    // Issue #3323 (CI AC2 follow-up 2026-09-12): sticky overflow fence.
    // Production fail-closed must survive MustDeopt consumption by a
    // concurrent caller (#2128). Cleared only by remount heal observing
    // dual-fresh green, or slot free/reuse. Soft never arms it.
    if (aura::compiler::typed_audit::production_defaults_active()) {
        // Issue #3948: same densify-stale refuse as TW apply_closure
        // (window → LCP → remap). Production gate is this load — Soft
        // never calls the helper (no window/remap on the quiet path).
        // Not keyed on JIT table epoch. Weak stub returns 0 when the
        // evaluator TU is not linked.
        // Issue #4046: pass the fiber's Guard evaluator when one is set
        // so per-eval LCP is consulted. Null id keeps the process-wide bit.
        // Soft never reaches this load (production gate above).
        if (aura_production_densify_stale_refuse(aura_current_eval_identity()) != 0) {
            tlock.unlock();
            aura_unlock_workspace_read();
            aura_jit_closure_record_stale_deopt();
            aura_jit_closure_record_safe_fallback();
            aura_deopt_inc();
            return closure_dispatch_leave_native();
        }
        // Issue #3972: surface the this-window remap arm at the JIT refuse
        // entry — #3948's helper covers window + LCP, and the remap half
        // needs an arena this TU never holds. Env cells are the tracked
        // keys the invoke will deref (same #2297 mirror the remount rewrite
        // matches); a tombstone hit leaves native so TW remaps via cl_copy.
        // Sits after the #3948 refuse (window → LCP → remap, same order as
        // TW apply_closure) and inside the production gate (Soft never
        // consults); not keyed on JIT table epoch.
        // Issue #4046: or any live arena last_object_remap_ (null owner arena
        // is not an allow).
        if (closure_env_cells_hit_window_remap_(static_cast<std::size_t>(closure_id)) ||
            closure_env_cells_hit_any_arena_remap_(static_cast<std::size_t>(closure_id))) {
            tlock.unlock();
            aura_unlock_workspace_read();
            aura_jit_closure_record_stale_deopt();
            aura_jit_closure_record_safe_fallback();
            aura_deopt_inc();
            return closure_dispatch_leave_native();
        }
        const size_t armed_cid = static_cast<size_t>(closure_id);
        if (armed_cid < g_closure_pure_anon_overflow_armed.size() &&
            g_closure_pure_anon_overflow_armed[armed_cid] != 0) {
            tlock.unlock();
            aura_unlock_workspace_read();
            aura_jit_closure_record_stale_deopt();
            aura_jit_closure_record_safe_fallback();
            aura_deopt_inc();
            return closure_dispatch_leave_native();
        }
    }
    // Issue #2128: MustDeoptBeforeNextCall — hard refuse native if reemit
    // matched this closure but remap did not retarget. Clear flag under
    // upgrade to exclusive so concurrent calls see at most one force-deopt.
    // Issue #3247: this exclusive clear is the consume path. The C ABI
    // getter is sticky observe and must not be treated as consume.
    //
    // Issue #2472: lock-downgrade TOCTOU — between shared unlock and exclusive
    // re-acquire, free (or free+realloc) can reuse cid. Stash func_id under
    // the shared lock; after exclusive, re-verify freed-clear + same func_id
    // + still must_deopt before clearing (Option A freed check + Option B
    // identity). Otherwise we would clear a *new* closure's must_deopt and
    // invalidate its cache entry under the recycled id.
    {
        size_t cid = static_cast<size_t>(closure_id);
        if (cid < g_closure_must_deopt.size() && g_closure_must_deopt[cid] != 0) {
            // Stash identity before dropping shared lock (Issue #2472).
            const int64_t orig_func_id =
                (cid < g_closure_func_ids.size()) ? g_closure_func_ids[cid] : -1;
            // Drop shared lock, re-take exclusive, clear flag, deopt.
            tlock.unlock();
            aura_unlock_workspace_read();
            {
                std::unique_lock<std::shared_mutex> wlock(g_closure_table_mtx);
                aura_lock_workspace_write();
                // Issue #2472: original closure freed while unlocked — bail
                // without touching must_deopt / cache of a recycled slot.
                if (cid < g_closure_freed.size() && g_closure_freed[cid] != 0) {
                    aura_bump_must_deopt_force_deopt_fail_total(1);
                    aura_deopt_inc();
                    aura_unlock_workspace_write();
                    return closure_dispatch_leave_native();
                }
                // Issue #2472: slot freed+realloced with a different func_id —
                // leave the new closure's flags alone (stale force-deopt).
                if (cid >= g_closure_func_ids.size() || g_closure_func_ids[cid] != orig_func_id) {
                    aura_bump_must_deopt_force_deopt_fail_total(1);
                    aura_deopt_inc();
                    aura_unlock_workspace_write();
                    return closure_dispatch_leave_native();
                }
                if (cid < g_closure_must_deopt.size() && g_closure_must_deopt[cid] != 0) {
                    // Issue #4417: remount-fail stays set. One-shot belts still clear.
                    if (!closure_remount_fail_sticky_unlocked(cid))
                        g_closure_must_deopt[cid] = 0;
                    // Poison bridge_epoch so dual-freshness also fails if
                    // another path re-enters before host rebuild.
                    if (!closure_remount_fail_sticky_unlocked(cid) &&
                        cid < g_closure_bridge_epochs.size())
                        g_closure_bridge_epochs[cid] = 0;
                    // Issue #4418: clobbered slot is not the one-shot belt.
                    if (closure_slot_foreign_unlocked(cid))
                        g_closure_must_deopt[cid] = 1;
                    invalidate_closure_cache_for(closure_id);
                    aura_bump_must_deopt_force_deopt_success_total(1);
                    aura_jit_closure_record_stale_deopt();
                    aura_jit_closure_record_safe_fallback();
                    aura_deopt_inc();
                } else {
                    // Raced with another force-deopt clearer — still refuse.
                    aura_bump_must_deopt_force_deopt_success_total(1);
                    aura_deopt_inc();
                }
                aura_unlock_workspace_write();
            }
            // Safe fallback: never run pre-reemit native for this entry.
            return closure_dispatch_leave_native();
        }
    }
    // Issue #4418: foreign slot stays off native after the one-shot belt
    // is cleared (explicit setter). The bit clears only on retarget.
    {
        const size_t foreign_cid = static_cast<size_t>(closure_id);
        if (closure_slot_foreign_unlocked(foreign_cid)) {
            tlock.unlock();
            aura_unlock_workspace_read();
            aura_jit_closure_record_stale_deopt();
            aura_jit_closure_record_safe_fallback();
            aura_deopt_inc();
            return closure_dispatch_leave_native();
        }
    }
    // Issue #1508 / #2371 / #2547: dual check (bridge_epoch + defuse/env)
    // + explicit cow_gen primary check before any JIT dispatch.
    // Every OpApply / OpCall lowers to aura_closure_call, so this is the
    // JIT "prologue" safety gate. Stale → try soft restamp (same cow_gen)
    // when safe; else hard-reject safe-fallback (no UAF). Cross true
    // workspace cow_gen → CowGenMismatch hard (#2547 / #2240).
    {
        size_t cid = static_cast<size_t>(closure_id);
        // Issue #2547: primary cow_gen check (cheap compare; zero cost when
        // domain inactive or same gen). Mismatch without dual miss still
        // hard-rejects — soft path is same-gen only.
        if (closure_cow_gen_mismatch_(cid)) {
            tlock.unlock();
            aura_unlock_workspace_read();
            cross_cow_note_hard_(CrossCowHardReject::CowGenMismatch);
            aura_bump_cross_cow_hard_reject_total();
            aura_jit_closure_record_stale_deopt();
            aura_jit_closure_record_safe_fallback();
            aura_deopt_inc();
            invalidate_closure_cache_for(closure_id);
            return closure_dispatch_leave_native();
        }
        // Issue #3323: acquire fence BEFORE sampling per-closure epoch so
        // overflow's release fence + overflow-epoch bump is visible. Soft
        // never bumps overflow epoch (ov_samp stays 0).
        const auto ov_samp = g_pure_anon_overflow_epoch.load(std::memory_order_relaxed);
        aura_jit_epoch_acquire_fence();
        std::uint64_t cap_bridge =
            cid < g_closure_bridge_epochs.size() ? g_closure_bridge_epochs[cid] : 0;
        std::uint64_t cap_defuse =
            cid < g_closure_defuse_versions.size() ? g_closure_defuse_versions[cid] : 0;
        std::uint64_t cap_table =
            cid < g_closure_table_epochs.size() ? g_closure_table_epochs[cid] : 0;
        if (ov_samp != 0 && g_pure_anon_overflow_epoch.load(std::memory_order_acquire) != ov_samp) {
            // Overflow raced after the local sample — re-read MustDeopt /
            // poisoned epoch before dual-fresh.
            if (cid < g_closure_must_deopt.size() && g_closure_must_deopt[cid] != 0) {
                tlock.unlock();
                aura_unlock_workspace_read();
                aura_jit_closure_record_stale_deopt();
                aura_jit_closure_record_safe_fallback();
                aura_deopt_inc();
                invalidate_closure_cache_for(closure_id);
                return closure_dispatch_leave_native();
            }
            cap_bridge = cid < g_closure_bridge_epochs.size() ? g_closure_bridge_epochs[cid] : 0;
            cap_defuse =
                cid < g_closure_defuse_versions.size() ? g_closure_defuse_versions[cid] : 0;
            cap_table = cid < g_closure_table_epochs.size() ? g_closure_table_epochs[cid] : 0;
        }
        if (!aura_is_jit_closure_fresh(cap_bridge, cap_defuse, cap_table)) {
            // Drop shared locks before exclusive soft migrate.
            tlock.unlock();
            aura_unlock_workspace_read();
            if (try_cross_cow_soft_migrate_(cid) != 0) {
                // Soft restamp succeeded — re-acquire shared and continue.
                // Issue #3851: re-check dual-fresh after soft-migrate.
                // Success stamps provenance only (not table epochs); a
                // poisoned/unstamped wash must not continue to native.
                tlock.lock();
                aura_lock_workspace_read();
                const std::uint64_t post_bridge =
                    cid < g_closure_bridge_epochs.size() ? g_closure_bridge_epochs[cid] : 0;
                const std::uint64_t post_defuse =
                    cid < g_closure_defuse_versions.size() ? g_closure_defuse_versions[cid] : 0;
                const std::uint64_t post_table =
                    cid < g_closure_table_epochs.size() ? g_closure_table_epochs[cid] : 0;
                if (!aura_is_jit_closure_fresh(post_bridge, post_defuse, post_table)) {
                    tlock.unlock();
                    aura_unlock_workspace_read();
                    aura_bump_cross_cow_hard_reject_total();
                    aura_jit_closure_record_stale_deopt();
                    aura_jit_closure_record_safe_fallback();
                    aura_deopt_inc();
                    invalidate_closure_cache_for(closure_id);
                    return closure_dispatch_leave_native();
                }
            } else {
                aura_bump_cross_cow_hard_reject_total();
                // Hard reject: invalidate_closure_cache_for takes its own locks.
                aura_jit_closure_record_stale_deopt();
                aura_jit_closure_record_safe_fallback();
                aura_deopt_inc();
                invalidate_closure_cache_for(closure_id);
                // Safe fallback: refuse native JIT call (no shared lock held).
                return closure_dispatch_leave_native();
            }
        }
        // Issue #3504: remount PRIMARY env_gen is not in dual-fresh.
        // When host env-frame tracking is active, captured==0 or mismatch
        // leaves native (same shape as dual-fresh / linear). live==0 skip.
        {
            const auto live_env = aura_get_aot_live_env_frame_version();
            if (live_env != 0) {
                const auto cap_env = cid < g_closure_env_gen.size() ? g_closure_env_gen[cid] : 0;
                if (cap_env != live_env) {
                    tlock.unlock();
                    aura_unlock_workspace_read();
                    aura_jit_closure_record_stale_deopt();
                    aura_jit_closure_record_safe_fallback();
                    aura_deopt_inc();
                    invalidate_closure_cache_for(closure_id);
                    return closure_dispatch_leave_native();
                }
            }
        }
        // Issue #2129: linear ownership dual-check when stamp is non-zero.
        // Host tracks linear ⇒ refuse native on epoch/frame drift (#2043).
        const std::uint8_t lin =
            cid < g_closure_linear_state.size() ? g_closure_linear_state[cid] : 0;
        if (lin != 0) {
            const char* cname = (cid < g_closure_names.size() && !g_closure_names[cid].empty())
                                    ? g_closure_names[cid].c_str()
                                    : nullptr;
            if (aura_jit_linear_epoch_safety_check(cname, lin, /*opcode=*/0) != 0) {
                aura_deopt_inc();
                invalidate_closure_cache_for(closure_id);
                aura_unlock_workspace_read();
                return closure_dispatch_leave_native();
            }
        }
        // Issue #3300: name-level peer pure-JIT soft-stale complement.
        // Owner-scoped hard invalidate does not advance g_aot_table_epoch
        // (preserve #2841/#2951), so dual-fresh stays green for peers;
        // consult the name side-table armed by the owner-scoped facade.
        // Hit → MustDeopt / one-shot local recompile (same as remount-fail
        // path) — never run pre-invalidate native for a peer-eval closure.
        const char* peer_cname = (cid < g_closure_names.size() && !g_closure_names[cid].empty())
                                     ? g_closure_names[cid].c_str()
                                     : nullptr;
        // Issue #3514: overflow fail-closed also covers anonymous
        // (peer_cname==nullptr). Named callers are marked on the cone.
        // Issue #3784: empty-name / anonymous peer closures of an
        // invalidated define — name table returns 0 for !name||!*name
        // unless overflow (#3300). Consult #3750 name-precise peer AOT
        // slot soft_stale via the closure's func_id / stable sid so they
        // leave native under production hard owner-scoped without
        // restoring process-wide clock bumps or #3070 all-slot.
        bool peer_leave_native = aura_aot_peer_jit_name_is_soft_stale(peer_cname) != 0;
        if (!peer_leave_native && peer_cname == nullptr) {
            std::int64_t check_id = 0;
            if (cid < g_closure_stable_func_ids.size() && g_closure_stable_func_ids[cid] != 0)
                check_id = static_cast<std::int64_t>(g_closure_stable_func_ids[cid]);
            else if (cid < g_closure_func_ids.size() && g_closure_func_ids[cid] > 0)
                check_id = g_closure_func_ids[cid];
            if (check_id > 0 && aura_aot_slot_is_soft_stale(check_id) != 0)
                peer_leave_native = true;
        }
        if (peer_leave_native) {
            tlock.unlock();
            aura_unlock_workspace_read();
            aura_jit_closure_record_stale_deopt();
            aura_jit_closure_record_safe_fallback();
            aura_deopt_inc();
            aura_aot_note_peer_jit_name_soft_stale_deopt();
            invalidate_closure_cache_for(closure_id);
            return closure_dispatch_leave_native();
        }
    }
    // Issue #3323: last-look MustDeopt before any native dispatch. Overflow
    // publishes MustDeopt + cache invalidate + release fence; this load
    // is the call-site observe-before-dispatch. Soft never sets the flag
    // on the overflow path (zero extra beyond the existing column load).
    {
        size_t cid = static_cast<size_t>(closure_id);
        if (cid < g_closure_must_deopt.size() && g_closure_must_deopt[cid] != 0) {
            tlock.unlock();
            aura_unlock_workspace_read();
            aura_jit_closure_record_stale_deopt();
            aura_jit_closure_record_safe_fallback();
            aura_deopt_inc();
            invalidate_closure_cache_for(closure_id);
            return closure_dispatch_leave_native();
        }
    }
    // Issue #3946: hold Moving for the native invoke (fast + slow). Token
    // is this frame — same #3857 inventory as apply_closure. Soft / !Moving:
    // note is a no-op. Constructed after refuse so source-cite windows for
    // #2472 / #3247 stay on the prologue.
    NativeMovingCanary native_moving_canary{static_cast<size_t>(closure_id)};
    (void)native_moving_canary;
    // Issue #3951: owner-thread cooperative edge. Hold-budget cancel
    // armed on this fiber can force-release here (same helper as
    // Fiber::check_gc_safepoint). Scheduler idle / busy-path re-arm only
    // — they do not unlock unique_lock from a foreign thread. Soft:
    // helper returns 0 after reject_enabled.
    // Issue #4407: a non-zero poll already force-released the unique
    // workspace lock and the C-ABI adopt layers. Do not enter native
    // and do not unlock_shared (the mutex is free; adopt depth is 0).
    const int hold_budget_released = aura_evaluator_try_hold_budget_fail_closed_at_safepoint();
    // Issue #3988: honor is_force_safepoint_requested the same way
    // check_gc_safepoint does (cancel peek + force-safepoint consume +
    // inbody force-release). Native entry is one cooperative edge;
    // JIT Jump / IR opcode stride poll in-loop. Soft: helper 0.
    const int safepoint_released = aura_jit_poll_hold_budget_safepoint();
    if (hold_budget_released != 0 || safepoint_released != 0)
        return closure_dispatch_leave_native();
    // ── Inline cache check (Issue #1707: generation double-check) ──
    int cache_idx = static_cast<int>(closure_id % CLOSURE_CACHE_SIZE);
    {
        auto& ce = g_closure_cache[cache_idx];
        const auto g1 = ce.generation.load(std::memory_order_acquire);
        // Odd generation ⇒ write in progress; miss to slow path.
        if ((g1 & 1ull) == 0) {
            // Snapshot payload before the acquire fence and closing generation load.
            const int64_t cached_cid = ce.closure_id.load(std::memory_order_relaxed);
            auto* fn = ce.fn.load(std::memory_order_relaxed);
            const int32_t raw_nlocals = ce.local_count.load(std::memory_order_relaxed);
            const int32_t nlocals = raw_nlocals > 0 ? raw_nlocals : ::aura::scale::kBits16;
            const int32_t arg_count = ce.arg_count.load(std::memory_order_relaxed);
            const int32_t env_count = ce.env_count.load(std::memory_order_relaxed);
            aura::util::thread_fence(std::memory_order_acquire);
            const auto g2 = ce.generation.load(std::memory_order_relaxed);
            if (g1 != g2) {
                g_closure_cache_generation_mismatch_total.fetch_add(1, std::memory_order_relaxed);
                // Fall through to slow path — torn or invalidated mid-read.
            } else if (cached_cid == closure_id && fn != nullptr) {
                // Issue #3441: fast path must consult deopt_pending before
                // calling the cached pre-mutate pointer. #3412 only wired
                // the slow named arm. Named: aura_jit_is_deopt_pending.
                // Unnamed/sid==0: deopt_pending_count (no new query key).
                // Soft: pending==0 / name-empty, one load (AC3).
                {
                    const size_t fast_cid = static_cast<size_t>(closure_id);
                    if (closure_call_deopt_pending_leave_native_(fast_cid)) {
                        if (auto* m = static_cast<aura::compiler::CompilerMetrics*>(
                                aura_get_aot_metrics())) {
                            m->deopt_pending_invoke_fallbacks.fetch_add(1,
                                                                        std::memory_order_relaxed);
                        }
                        aura_unlock_workspace_read();
                        invalidate_closure_cache_for(closure_id);
                        return closure_dispatch_leave_native();
                    }
                }
                // Fast path: use snapshot (not live ce fields after gen check).
                // Issue #5222: a variadic callee's OpArg rest pack reads
                // every actual argument, so the copy must not stop at the
                // nominal arg_count (a 3-arg call to (define (f a . r) ...)
                // left locals[2] zeroed and packed (2 0)). A fixed callee
                // ignores slots past its params; cap by the locals buffer.
                const int32_t arg_cap = nlocals - env_count;
                int32_t nargs =
                    static_cast<int32_t>(argc) < arg_cap ? static_cast<int32_t>(argc) : arg_cap;
                if (nargs < 0)
                    nargs = 0;
                std::array<int64_t, ::aura::scale::kBits64> stack_buf;
                std::vector<int64_t> heap_buf;
                int64_t* locals = stack_buf.data();
                if (static_cast<size_t>(nlocals) > stack_buf.size()) {
                    heap_buf.resize(static_cast<size_t>(nlocals), 0);
                    locals = heap_buf.data();
                } else {
                    for (int32_t i = 0; i < nlocals; ++i)
                        locals[i] = 0;
                }
                size_t cid_cast = static_cast<size_t>(closure_id);
                const bool use_arena =
                    cid_cast < g_closure_is_arena.size() && g_closure_is_arena[cid_cast] != 0 &&
                    cid_cast < g_arena_closure_envs.size() && g_arena_closure_envs[cid_cast];
                if (use_arena) {
                    int64_t* arena_env = g_arena_closure_envs[cid_cast];
                    size_t asz = cid_cast < g_arena_closure_env_sizes.size()
                                     ? g_arena_closure_env_sizes[cid_cast]
                                     : 0;
                    for (int32_t i = 0; i < env_count; ++i) {
                        if (static_cast<size_t>(i) < asz)
                            // Issue #4328: deref the bound (post-chase) payload,
                            // not a densify-old cell key (Moving relocate).
                            locals[i] = native_moving_canary.rewrite_cell(arena_env[i]);
                    }
                } else {
                    auto& env = g_closure_envs[cid_cast];
                    for (int32_t i = 0; i < env_count && static_cast<size_t>(i) < env.size(); ++i)
                        locals[i] = native_moving_canary.rewrite_cell(env[i]);
                }
                for (int32_t i = 0; i < nargs; ++i)
                    locals[env_count + i] = args[i];
                // Issue #4567: MakeClosure inside the native body takes the
                // unique table lock, then the workspace write. This frame
                // holds the shared lock and the workspace read; shared_mutex
                // is not recursive. Locals are already copied. Drop both,
                // call, then reacquire the shared lock so the moving canary
                // dtor still unnotes under it. Do not unlock the read twice.
                tlock.unlock();
                aura_unlock_workspace_read();
                // Issue #4601: publish this activation's closure id for the
                // direct self-call lowering (save/restore for nesting).
                const int64_t prev_native_self = g_native_self_id;
                g_native_self_id = self_word;
                int64_t fast_result = fn(locals, static_cast<uint32_t>(argc));
                g_native_self_id = prev_native_self;
                tlock.lock();
                return fast_result;
            }
        }
    }
    // ── Slow path: full dispatch + cache update ──
    int64_t func_id = g_closure_func_ids[static_cast<size_t>(closure_id)];
    // Resolve JitFnEntry: primary table → overflow map → name map (#1303/#1304).
    // Already hold read lock — do NOT call aura_lookup_fn_by_name (would re-lock).
    JitFnEntry entry{};
    bool have_entry = false;
    if (jit_id_in_primary(func_id) && g_jit_fns[func_id].fn) {
        entry = g_jit_fns[func_id];
        have_entry = true;
    } else if (func_id >= kJitPrimaryFnSlots) {
        auto oit = g_jit_fns_overflow.find(func_id);
        if (oit != g_jit_fns_overflow.end() && oit->second.fn) {
            entry = oit->second;
            have_entry = true;
        }
    }
    if (!have_entry) {
        // Issue #1303: name-based fallback uses full JitFnEntry (not fn-as-func_id).
        if (static_cast<size_t>(closure_id) < g_closure_names.size()) {
            const std::string& cname = g_closure_names[static_cast<size_t>(closure_id)];
            if (!cname.empty()) {
                auto nit = g_jit_fns_by_name.find(cname);
                if (nit != g_jit_fns_by_name.end() && nit->second.fn) {
                    entry = nit->second;
                    have_entry = true;
                }
            }
        }
    }
    if (!have_entry || !entry.fn) {
        aura_unlock_workspace_read();
        return closure_dispatch_leave_native();
    }
    size_t slow_cid = static_cast<size_t>(closure_id);
    // Issue #3412: production facade early-return leaves g_jit_fns live.
    // AuraJIT fn_trackers_ already deopt_pending-refuse on CompilerService
    // lookup, but aura_closure_call slow path dereferences
    // g_jit_fns[func_id].fn directly. Consult aura_jit_is_deopt_pending(name)
    // before calling pre-mutate native. AC1: live named closures of F
    // cannot execute pre-mutate g_jit_fns.fn after production
    // mark_define_dirty / invalidate_function. AC3: owner-scoped multi-
    // eval — owner unbound via deopt_pending; peers still use #3300
    // name soft-stale (do not force-bump g_aot_table_epoch). AC4: no new
    // query keys; reuses existing deopt_pending_invoke_fallbacks counter
    // (aura_jit.cpp:3068 / :3385 path). AC2: Soft / Off — aura_jit_is_deopt_
    // pending returns 0 when batch_deopt not stamped (zero extra cost).
    if (slow_cid < g_closure_names.size()) {
        const std::string& slow_cname = g_closure_names[slow_cid];
        if (!slow_cname.empty() && aura_jit_is_deopt_pending(slow_cname.c_str()) != 0) {
            if (auto* m = static_cast<aura::compiler::CompilerMetrics*>(aura_get_aot_metrics())) {
                m->deopt_pending_invoke_fallbacks.fetch_add(1, std::memory_order_relaxed);
            }
            aura_unlock_workspace_read();
            invalidate_closure_cache_for(closure_id);
            return closure_dispatch_leave_native();
        }
    }
    // Issue #3441: unnamed / sid==0 never took the #3412 named gate
    // (`!slow_cname.empty()`). Production Defer leaves g_jit_fns.fn live
    // and remount skipped. Consult deopt_pending_count (same AuraJIT
    // table, no new query key). Soft: count is 0. Issue #3977: owner-
    // scoped last bump skips the count as the unnamed gate.
    if ((slow_cid >= g_closure_names.size() || g_closure_names[slow_cid].empty()) &&
        closure_call_deopt_pending_leave_native_(slow_cid)) {
        if (auto* m = static_cast<aura::compiler::CompilerMetrics*>(aura_get_aot_metrics())) {
            m->deopt_pending_invoke_fallbacks.fetch_add(1, std::memory_order_relaxed);
        }
        aura_unlock_workspace_read();
        invalidate_closure_cache_for(closure_id);
        return closure_dispatch_leave_native();
    }
    // Stack buffer for small locals, fallback to heap for large
    int32_t nlocals = entry.local_count > 0 ? entry.local_count : ::aura::scale::kBits16;
    std::array<int64_t, ::aura::scale::kBits64> stack_buf;
    std::vector<int64_t> heap_buf;
    int64_t* locals = stack_buf.data();
    if (static_cast<size_t>(nlocals) > stack_buf.size()) {
        heap_buf.resize(static_cast<size_t>(nlocals), 0);
        locals = heap_buf.data();
    } else {
        for (int32_t i = 0; i < nlocals; ++i)
            locals[i] = 0;
    }
    // Place captured env values first (arena-mode freeable env, else heap)
    const bool slow_use_arena =
        slow_cid < g_closure_is_arena.size() && g_closure_is_arena[slow_cid] != 0 &&
        slow_cid < g_arena_closure_envs.size() && g_arena_closure_envs[slow_cid];
    if (slow_use_arena) {
        int64_t* arena_env = g_arena_closure_envs[slow_cid];
        // Issue #1302: bound by recorded arena allocation size.
        size_t asz =
            slow_cid < g_arena_closure_env_sizes.size() ? g_arena_closure_env_sizes[slow_cid] : 0;
        for (int32_t i = 0; i < entry.env_count; ++i)
            if (i < nlocals && static_cast<size_t>(i) < asz)
                // Issue #4328: bound (post-chase) payload, not a stale key.
                locals[i] = native_moving_canary.rewrite_cell(arena_env[i]);
    } else {
        auto& env = g_closure_envs[slow_cid];
        for (size_t i = 0; i < env.size(); ++i) {
            if (i < static_cast<size_t>(nlocals))
                locals[i] = native_moving_canary.rewrite_cell(env[i]);
        }
    }
    // Place call arguments after env
    size_t env_count_check =
        slow_use_arena ? static_cast<size_t>(entry.env_count) : g_closure_envs[slow_cid].size();
    // Prefer actual freeable env size when smaller than env_count (partial capture).
    if (slow_use_arena && slow_cid < g_arena_closure_env_sizes.size()) {
        env_count_check = std::min(env_count_check, g_arena_closure_env_sizes[slow_cid]);
    }
    int32_t env_offset = static_cast<int32_t>(env_count_check);
    // Issue #5222: same as the fast path — copy every actual argument so a
    // variadic rest pack sees them all; cap by the locals buffer.
    const int32_t slow_arg_cap = nlocals - env_offset;
    int32_t nargs =
        static_cast<int32_t>(argc) < slow_arg_cap ? static_cast<int32_t>(argc) : slow_arg_cap;
    if (nargs < 0)
        nargs = 0;
    for (int32_t i = 0; i < nargs; ++i) {
        int32_t slot = env_offset + i;
        if (slot < nlocals)
            locals[slot] = args[i];
    }
    // Issue #4567: same drop as the fast path. aura_alloc_closure needs the
    // unique table lock and the workspace write, and neither can be taken
    // while this frame holds the shared lock and the workspace read.
    tlock.unlock();
    aura_unlock_workspace_read();
    // Issue #4601: publish this activation's closure id for the direct
    // self-call lowering (same save/restore as the fast path).
    const int64_t prev_native_self = g_native_self_id;
    g_native_self_id = self_word;
    int64_t result = entry.fn(locals, static_cast<uint32_t>(argc));
    g_native_self_id = prev_native_self;
    // ── Update cache (Issue #1305: write under exclusive lock — not read lock) ──
    // Pre-#1305 updated 5 fields under read lock → TOCTOU with concurrent
    // fast-path readers sharing the same cache_idx (hash collision).
    // Issue #1707: generation bumps bracket the multi-field write.
    // Issue #4567: reacquire table then workspace (#157). A slot freed or
    // reused while native ran must not publish this fn under the new id.
    tlock.lock();
    const bool slot_live = slow_cid < g_closure_func_ids.size() &&
                           g_closure_func_ids[slow_cid] == func_id &&
                           (slow_cid >= g_closure_freed.size() || g_closure_freed[slow_cid] == 0);
    if (slot_live) {
        aura_lock_workspace_write();
        write_closure_cache_entry(g_closure_cache[cache_idx], closure_id, entry.fn,
                                  entry.local_count, entry.arg_count,
                                  static_cast<int32_t>(env_count_check));
        aura_unlock_workspace_write();
    }
    return result;
}
// Issue #3635: C ABI preserved for JIT'd code + lib/runtime.c symbol
// registration — thin forward to the blessed entry. aura_jit.cpp hands
// out this symbol (reg("aura_closure_call", ...)); all traffic lands in
// the checked transaction above.
extern "C" int64_t aura_closure_call(int64_t closure_id, int64_t* args, int64_t argc) {
    return aura_closure_dispatch_native_checked(closure_id, args, argc);
}
// === Top-level value-define cells (Issue #272 Cycle 5) ===
// IR TopCellLoad reads evaluator_.cells(), not g_cell_heap (NewCell/CellGet).
// CompilerService registers a getter callback so JIT-compiled code can load
// value-define bindings live (survives cell slot updates on redefine).
using TopCellGetFn = int64_t (*)(void* user_data, int64_t index);
static TopCellGetFn g_top_cell_get = nullptr;
static void* g_top_cell_user_data = nullptr;
extern "C" void aura_set_top_cell_getter(int64_t (*fn)(void*, int64_t), void* user_data) {
    // Issue #1312 (P0): write under workspace write lock so readers of
    // g_top_cell_get + g_top_cell_user_data never see a torn pair.
    aura_lock_workspace_write();
    g_top_cell_user_data = user_data;
    g_top_cell_get = fn;
    aura_unlock_workspace_write();
}
extern "C" void aura_clear_top_cell_getter_if_user(void* user) {
    // Must not take workspace lock via hooks: teardown may already have
    // cleared them, or they still point at `user` being destroyed.
    if (!user)
        return;
    if (g_top_cell_user_data == user) {
        g_top_cell_get = nullptr;
        g_top_cell_user_data = nullptr;
    }
}
// Issue #4682 (6b): the TW native tier loads its self word from a private
// evaluator cell via TopCellLoad. g_top_cell_get is process-wide and
// last-writer-wins across CompilerService instances (and unset outside a
// JIT eval), so that load could read another evaluator's cells (→ 0): the
// direct self-call guard then missed and every recursive call returned 0.
// The tier publishes (index, word) here for the duration of a native call.
static thread_local int64_t g_tier_self_cell_idx = -1;
static thread_local int64_t g_tier_self_cell_word = 0;
extern "C" void aura_jit_tier_self_cell_swap(int64_t* idx, int64_t* word) noexcept {
    const int64_t pi = g_tier_self_cell_idx;
    const int64_t pw = g_tier_self_cell_word;
    g_tier_self_cell_idx = *idx;
    g_tier_self_cell_word = *word;
    *idx = pi;
    *word = pw;
}
// The tier worker thread owns a private AuraJIT. AuraJIT::init() resets the
// process runtime (hash tables, string / float pools, closure cache) for a
// fresh session; done from the worker it wiped every live hash table of the
// running program (and raced the main thread). The worker suppresses that
// reset for its own thread.
static thread_local bool g_runtime_reset_suppressed = false;
extern "C" void aura_jit_suppress_runtime_reset_this_thread(int on) noexcept {
    g_runtime_reset_suppressed = on != 0;
}
extern "C" int aura_jit_runtime_reset_suppressed_this_thread(void) noexcept {
    return g_runtime_reset_suppressed ? 1 : 0;
}
extern "C" int64_t aura_top_cell_get(int64_t cell_index) {
    if (cell_index >= 0 && cell_index == g_tier_self_cell_idx)
        return g_tier_self_cell_word;
    aura_lock_workspace_read();
    int64_t result = 0;
    if (g_top_cell_get && cell_index >= 0)
        result = g_top_cell_get(g_top_cell_user_data, cell_index);
    aura_unlock_workspace_read();
    return result;
}
// Issue #6181: TopCellStore bridge (nonlocal set! in Tier-1). The service
// callback promotes arena values, records GC barriers and seals workspace
// hashes through Evaluator::store_cell_value.
inline int64_t (*g_top_cell_set)(void* user_data, int64_t index, int64_t value) = nullptr;
inline void* g_top_cell_set_user_data = nullptr;
extern "C" void aura_set_top_cell_setter(int64_t (*fn)(void*, int64_t, int64_t), void* user_data) {
    aura_lock_workspace_write();
    g_top_cell_set_user_data = user_data;
    g_top_cell_set = fn;
    aura_unlock_workspace_write();
}
extern "C" void aura_clear_top_cell_setter_if_user(void* user) {
    if (!user)
        return;
    if (g_top_cell_set_user_data == user) {
        g_top_cell_set = nullptr;
        g_top_cell_set_user_data = nullptr;
    }
}
extern "C" void aura_top_cell_store(int64_t cell_index, int64_t value) {
    aura_lock_workspace_write();
    if (g_top_cell_set && cell_index >= 0)
        (void)g_top_cell_set(g_top_cell_set_user_data, cell_index, value);
    aura_unlock_workspace_write();
}
// Issue #4603: an error value that escapes JIT code (a non-pair car/cdr,
// an error-valued primitive result) has no arm in aura_display_value; the
// pre-fix fallback printed the raw tagged word ("33" for (car 5)). The
// evaluator owns error_values_ and the #4497 run-failed counter, so it
// names the error on stderr through this hook — the same body the tree
// walker and the IR display prim run. Unwired (AOT / light-link) keeps
// the raw dump.
struct JitErrorDisplayHook {
    void (*fn)(void*, std::int64_t) = nullptr;
    void* user = nullptr;
};
inline std::mutex g_error_display_mtx;
inline JitErrorDisplayHook g_error_display;
extern "C" void aura_set_jit_error_display(void (*fn)(void*, std::int64_t), void* user) {
    std::scoped_lock lock(g_error_display_mtx);
    g_error_display = {fn, user};
}
extern "C" void aura_clear_jit_error_display_if_user(void* user) {
    std::scoped_lock lock(g_error_display_mtx);
    if (g_error_display.user == user)
        g_error_display = {};
}
// Issue #4321: JIT keyword literals. The intern callback writes
// Evaluator::keyword_table_ (same slots the tree walker uses).
// No workspace lock here: try_jit_execute already holds the mutate
// shared lock, and nesting the workspace lock deadlocks. The walker
// interns the same way on the eval thread.
struct JitKeywordHooks {
    int64_t (*intern)(void*, const char*) = nullptr;
    const char* (*name)(void*, int64_t) = nullptr;
    void* user = nullptr;
};
inline JitKeywordHooks g_keyword_hooks;
inline std::mutex g_keyword_hooks_mtx;
extern "C" void aura_set_keyword_hooks(int64_t (*intern)(void*, const char*),
                                       const char* (*name)(void*, int64_t), void* user_data) {
    std::scoped_lock lock(g_keyword_hooks_mtx);
    g_keyword_hooks.intern = intern;
    g_keyword_hooks.name = name;
    g_keyword_hooks.user = user_data;
}
extern "C" void aura_clear_keyword_hooks_if_user(void* user) {
    if (!user)
        return;
    std::scoped_lock lock(g_keyword_hooks_mtx);
    if (g_keyword_hooks.user == user)
        g_keyword_hooks = {};
}
int64_t aura_intern_keyword(const char* name) {
    int64_t (*fn)(void*, const char*) = nullptr;
    void* user = nullptr;
    {
        std::scoped_lock lock(g_keyword_hooks_mtx);
        fn = g_keyword_hooks.intern;
        user = g_keyword_hooks.user;
    }
    if (!fn)
        return 0;
    return fn(user, name ? name : "");
}
// Issue #4727: JIT quoted-symbol atoms. Mirrors the keyword hooks: the
// intern callback goes through Evaluator::intern_symbol (name-keyed, global
// to the evaluator), so a symbol compiled into native code and the same
// literal in the walker are the SAME value — that is what makes eq? #t
// across the tier face and a workspace layer.
struct JitSymbolHooks {
    int64_t (*intern)(void*, const char*) = nullptr;
    const char* (*name)(void*, int64_t) = nullptr;
    void* user = nullptr;
};
inline JitSymbolHooks g_symbol_hooks;
inline std::mutex g_symbol_hooks_mtx;
extern "C" void aura_set_symbol_hooks(int64_t (*intern)(void*, const char*),
                                      const char* (*name)(void*, int64_t), void* user_data) {
    std::scoped_lock lock(g_symbol_hooks_mtx);
    g_symbol_hooks.intern = intern;
    g_symbol_hooks.name = name;
    g_symbol_hooks.user = user_data;
}
extern "C" void aura_clear_symbol_hooks_if_user(void* user) {
    if (!user)
        return;
    std::scoped_lock lock(g_symbol_hooks_mtx);
    if (g_symbol_hooks.user == user)
        g_symbol_hooks = {};
}
extern "C" int64_t aura_intern_symbol(const char* name) {
    int64_t (*fn)(void*, const char*) = nullptr;
    void* user = nullptr;
    {
        std::scoped_lock lock(g_symbol_hooks_mtx);
        fn = g_symbol_hooks.intern;
        user = g_symbol_hooks.user;
    }
    if (!fn)
        return 0;
    return fn(user, name ? name : "");
}
extern "C" const char* aura_symbol_name(int64_t idx) {
    static thread_local std::string tls;
    const char* (*fn)(void*, int64_t) = nullptr;
    void* user = nullptr;
    {
        std::scoped_lock lock(g_symbol_hooks_mtx);
        fn = g_symbol_hooks.name;
        user = g_symbol_hooks.user;
    }
    if (!fn || idx < 0)
        return nullptr;
    const char* s = fn(user, idx);
    if (!s)
        return nullptr;
    tls = s;
    return tls.c_str();
}
extern "C" const char* aura_keyword_name(int64_t idx) {
    static thread_local std::string tls;
    const char* (*fn)(void*, int64_t) = nullptr;
    void* user = nullptr;
    {
        std::scoped_lock lock(g_keyword_hooks_mtx);
        fn = g_keyword_hooks.name;
        user = g_keyword_hooks.user;
    }
    if (!fn || idx < 0)
        return nullptr;
    const char* s = fn(user, idx);
    if (!s)
        return nullptr;
    tls = s;
    return tls.c_str();
}
// === Cell runtime ===
static std::vector<int64_t> g_cell_heap;
// Issue #4093: owner-principal stamps parallel to g_cell_heap (entry i is
// the capability tenant that allocated g_cell_heap[i] via aura_new_cell;
// 0 = unstamped legacy cell). File-local next to the static heap — same
// visibility class, no second capability model.
static std::vector<std::uint64_t> g_cell_tenants;
// Issue #4093: JIT production-face tenant gate for the process-global
// cell / hash / pair heaps — the same shape as the #4057 set-car!/set-cdr!
// arm. Production face = sandbox mode != 0 and (Strict or Restricted+MT).
// A slot whose owner stamp differs from the caller principal is skipped and
// the deny goes through the owner's check_workspace_isolation (IsolationDeny
// SE with fiber id + Mutation epoch, #2388 single record_audit path;
// cross-grants still allow, and check_boundary_ex's #3365 arm refuses
// Strict/MT-unstamped refs). Mutate stays the write choke (#3720/#4018);
// the gate runs after the grant and never replaces it. Soft/Off: face is
// false, the tenant arrays are never read (zero-cost contract — no tenant
// load on the previously free read paths).
//
// Hooks follow the #4036 owner wiring (strong defs in service.ixx, weak
// stubs in aura_jit_prim_dispatch_stub.cpp; unwired owner → face off).
extern "C" int aura_jit_owner_sandbox_mode(void) noexcept;
extern "C" int aura_jit_owner_check_isolation(std::uint64_t target_tenant, std::uint64_t ref_tenant,
                                              std::uint16_t bits, const char* op) noexcept;
// Face probe only — must run BEFORE any g_*_tenants load so Soft/Off keeps
// the zero-cost contract (no tenant load). Takes the sandbox mode explicitly:
// the production ABI passes the owner hook value, the #4036-style checked
// seams pass the test's face.
static bool jit_tenant_gate_armed(int sandbox_mode) {
    return sandbox_mode != 0 && (sandbox_mode == 2 || ::aura::core::sandbox::is_strict() ||
                                 ::aura::core::provenance::multi_tenant_env_active());
}
// Armed-face compare: returns true when the access must be SKIPPED. A stamp
// mismatch denies locally (the #4057 set-car!/set-cdr! shape — no cross-grant
// walk on the JIT heap path) and the deny is fired through the owner's
// check_workspace_isolation for the IsolationDeny SE record (fiber id +
// Mutation epoch, #2388 single record_audit path); the hook return is not
// consulted for the access decision. Issue #4134: the hook itself now fails
// closed when the owner is unwired (return 0) so callers honoring the
// return cannot false-allow; the local skip decision is unchanged.
// slot_tenant == caller (incl. 0 == 0, same as the #4057 pair arm) passes
// without a boundary round-trip.
static bool jit_tenant_gate(std::uint64_t slot_tenant, std::uint64_t caller_tenant,
                            const char* op) {
    if (slot_tenant == caller_tenant)
        return false;
    (void)aura_jit_owner_check_isolation(caller_tenant, slot_tenant,
                                         aura::compiler::security::kEffectMutate, op);
    return true;
}
// Issue #4110: the tree-walker half of the hash gate. The
// evaluator_primitives_vector.cpp prims (hash-ref / hash-has-key? /
// hash-set! / hash-remove!) probed g_hash_tables[hidx] with no tenant
// compare, so under the production face the interpreter still returned
// values from / wrote a foreign principal into the process-global table
// (the JIT side denies since #4093). Same armed-face compare the checked
// seams run, exported because jit_tenant_gate(_armed) are TU-static here;
// unarmed keeps the zero-cost contract (no g_hash_tenants load). Tests
// drive caller/face explicitly (#4036 light-link rationale).
extern "C" bool aura_hash_gate_checked(std::uint64_t hidx, std::uint64_t caller_tenant,
                                       int sandbox_mode, const char* op) {
    if (!jit_tenant_gate_armed(sandbox_mode))
        return false; // unarmed: today's probe, no tenant load
    const std::scoped_lock registry_lock(aura_hash_registry_mutex());
    const std::uint64_t slot_tenant = (hidx < g_hash_tenants.size()) ? g_hash_tenants[hidx] : 0;
    return jit_tenant_gate(slot_tenant, caller_tenant, op);
}
int64_t aura_new_cell() {
    // Issue #157 Phase 2: write lock — push_back on g_cell_heap
    // is the same race as aura_alloc_pair.
    aura_lock_workspace_write();
    int64_t id = static_cast<int64_t>(g_cell_heap.size());
    g_cell_heap.push_back(0);
    note_cell_heap_write_(); // Issue #4601: invalidate JIT cell-read caches
    // Issue #4093: stamp the owning principal parallel to the cell (the
    // #4057 pair-slot shape) at the same publish point as the slot.
    if (g_cell_tenants.size() < g_cell_heap.size())
        g_cell_tenants.resize(g_cell_heap.size(), 0);
    g_cell_tenants[static_cast<std::size_t>(id)] = aura_jit_owner_capability_tenant();
    aura_unlock_workspace_write();
    return id;
}
// Issue #4093: explicit-tenant alloc seam (same #4036 rationale as
// aura_alloc_closure_tenant) — tests/tools whose link order shadows the
// strong owner hook, or that need a legacy unstamped (0) / foreign stamp,
// drive the stamp directly. Same g_cell_tenants field, same stamp point;
// not a second capability model.
extern "C" int64_t aura_new_cell_tenant(int64_t owner_tenant) {
    aura_lock_workspace_write();
    int64_t id = static_cast<int64_t>(g_cell_heap.size());
    g_cell_heap.push_back(0);
    note_cell_heap_write_(); // Issue #4601: invalidate JIT cell-read caches
    if (g_cell_tenants.size() < g_cell_heap.size())
        g_cell_tenants.resize(g_cell_heap.size(), 0);
    g_cell_tenants[static_cast<std::size_t>(id)] = static_cast<std::uint64_t>(owner_tenant);
    aura_unlock_workspace_write();
    return id;
}
// Issue #4093: explicit-context cell read — the gate body shared by the
// production ABI and the checked seam (#4036 aura_free_closure_checked
// shape: light-link test binaries shadow the strong owner hooks with weak
// fail-closed stubs, so tests drive caller/face explicitly; same body, no
// second model).
struct CellGetTlsCache {
    std::uint64_t epoch = 0;
    std::uint64_t caller_tenant = 0;
    int sandbox_mode = -1;
    int64_t cell_id = -1;
    int64_t value = 0;
};
constexpr std::size_t kCellGetTlsCacheSlots = 8;
static thread_local std::array<CellGetTlsCache, kCellGetTlsCacheSlots> g_cell_get_tls_cache{};
static inline bool cell_get_tls_hit(int64_t cell_id, std::uint64_t caller_tenant, int sandbox_mode,
                                    std::uint64_t epoch, int64_t* out) noexcept {
    if (cell_id < 0)
        return false;
    const auto& entry =
        g_cell_get_tls_cache[static_cast<std::size_t>(cell_id) & (kCellGetTlsCacheSlots - 1u)];
    if (entry.cell_id == cell_id && entry.epoch == epoch && entry.caller_tenant == caller_tenant &&
        entry.sandbox_mode == sandbox_mode) {
        *out = entry.value;
        return true;
    }
    return false;
}
static inline void cell_get_tls_put(int64_t cell_id, std::uint64_t caller_tenant, int sandbox_mode,
                                    std::uint64_t epoch, int64_t value) noexcept {
    auto& entry =
        g_cell_get_tls_cache[static_cast<std::size_t>(cell_id) & (kCellGetTlsCacheSlots - 1u)];
    entry.epoch = epoch;
    entry.caller_tenant = caller_tenant;
    entry.sandbox_mode = sandbox_mode;
    entry.cell_id = cell_id;
    entry.value = value;
}
extern "C" int64_t aura_cell_get_checked(int64_t cell_id, std::uint64_t caller_tenant,
                                         int sandbox_mode) {
    if (is_ir_bridge_cell(cell_id)) {
        std::int64_t out = 0;
        if (aura_ir_bridge_cell_get != nullptr &&
            aura_ir_bridge_cell_get(aura::compiler::types::ref_index(cell_id) & kIrBridgeIndexMask,
                                    &out) != 0)
            return rebase_ir_cell_out(out);
        return 0;
    }
    const std::uint64_t epoch = __atomic_load_n(&aura_cell_heap_epoch, __ATOMIC_ACQUIRE);
    int64_t cached = 0;
    if (cell_get_tls_hit(cell_id, caller_tenant, sandbox_mode, epoch, &cached))
        return cached;
    // Issue #157 Phase 2: read lock — read g_cell_heap[id].
    aura_lock_workspace_read();
    int64_t result = 0;
    bool cacheable = false;
    if (cell_id >= 0 && static_cast<size_t>(cell_id) < g_cell_heap.size()) {
        // Issue #4093: production-face tenant gate; the face probe precedes
        // the stamp load so Soft/Off never reads g_cell_tenants.
        if (jit_tenant_gate_armed(sandbox_mode)) {
            const std::uint64_t slot_tenant =
                (static_cast<size_t>(cell_id) < g_cell_tenants.size())
                    ? g_cell_tenants[static_cast<std::size_t>(cell_id)]
                    : 0;
            if (jit_tenant_gate(slot_tenant, caller_tenant, "cell-ref")) {
                aura_unlock_workspace_read();
                return 0;
            }
        }
        result = g_cell_heap[static_cast<size_t>(cell_id)];
        cacheable = true;
    }
    const std::uint64_t post_epoch = __atomic_load_n(&aura_cell_heap_epoch, __ATOMIC_ACQUIRE);
    aura_unlock_workspace_read();
    if (cacheable && post_epoch == epoch)
        cell_get_tls_put(cell_id, caller_tenant, sandbox_mode, epoch, result);
    return result;
}
int64_t aura_cell_get(int64_t cell_id) {
    return aura_cell_get_checked(cell_id, aura_jit_owner_capability_tenant(),
                                 aura_jit_owner_sandbox_mode());
}
// Issue #3720 / #4018: JIT cell / hash writes share Evaluator require_effect.
// Weak stub in aura_jit_prim_dispatch_stub.cpp returns 0 (fail-closed).
extern "C" int aura_jit_owner_require_effect(std::uint16_t bits, const char* op) noexcept;
// Issue #4093: explicit-context cell write — the #4018 Mutate choke stays in
// the production wrapper (hook-driven, #3720-covered); the checked seam
// isolates the owner-compare semantics for light-link tests.
extern "C" void aura_jit_ev_req_arena_promote_val(std::int64_t raw_val, const char* site)
    __attribute__((weak));
extern "C" void aura_cell_set_checked(int64_t cell_id, int64_t val, std::uint64_t caller_tenant,
                                      int sandbox_mode) {
    const auto barrier = aura_gc_barrier_load();
    if ((barrier & kAuraGcBarrierArena) != 0 && aura_jit_ev_req_arena_promote_val != nullptr)
        aura_jit_ev_req_arena_promote_val(val, "global-set");
    // Issue #5640: write through to the interpreter cell (OSR handoff).
    if (is_ir_bridge_cell(cell_id)) {
        if (aura_ir_bridge_cell_set != nullptr &&
            aura_ir_bridge_cell_set(aura::compiler::types::ref_index(cell_id) & kIrBridgeIndexMask,
                                    unbase_ir_cell_in(val)) != 0)
            note_cell_heap_write_(); // keep native cell-read caches coherent
        return;
    }
    // Issue #157 Phase 2: write lock — write g_cell_heap[id].
    aura_lock_workspace_write();
    if (cell_id >= 0 && static_cast<size_t>(cell_id) < g_cell_heap.size()) {
        // Issue #4093: Mutate stays the write choke (#4018) in the
        // production wrapper; it does not replace the owner compare — the
        // production-face tenant gate runs after the grant passes and skips
        // the write on a foreign / Strict-MT-unstamped cell (deny fired via
        // check_workspace_isolation, slot unchanged). Face probe precedes
        // the stamp load (Soft/Off zero-cost contract).
        if (jit_tenant_gate_armed(sandbox_mode)) {
            const std::uint64_t slot_tenant =
                (static_cast<size_t>(cell_id) < g_cell_tenants.size())
                    ? g_cell_tenants[static_cast<std::size_t>(cell_id)]
                    : 0;
            if (jit_tenant_gate(slot_tenant, caller_tenant, "cell-set!")) {
                aura_unlock_workspace_write();
                return;
            }
        }
        if ((barrier & kAuraGcBarrierSatb) != 0)
            aura_gc_satb_record_slow(g_cell_heap[static_cast<size_t>(cell_id)]);
        g_cell_heap[static_cast<size_t>(cell_id)] = val;
        if ((barrier & kAuraGcBarrierCard) != 0 && !gc_raw_is_no_pointer_imm(val))
            aura_gc_card_record_val(val);
        note_cell_heap_write_(); // Issue #4601: invalidate JIT cell-read caches
    }
    aura_unlock_workspace_write();
}
// Issue #4600/#4606 family: the JIT'd __top__'s define-cell binds are
// compiler plumbing (the loader publishing each define's closure — the
// tree-walker's define processing writes the same binding through internal
// paths that never cross this choke). Routing them through the #4018
// require_effect Mutate gate denied every bind in a session-less exec_jit
// (production face: peek_audit_mutation_id==0 fail-closed), leaving all
// define cells empty — every closure read coerced to id 0 and multi-define
// programs computed wrong values. This entry keeps the tenant gate +
// workspace write lock (checked) but not the user-mutation choke.
extern "C" void aura_cell_set_jit_bind(int64_t cell_id, int64_t val) {
    aura_cell_set_checked(cell_id, val, aura_jit_owner_capability_tenant(),
                          aura_jit_owner_sandbox_mode());
}
// Issue #5640: language-level set! on a captured cell. The EDSL mutate choke
// on aura_cell_set is fail-closed in a session-less exec_jit (no audit
// mutation id), which silently dropped every captured-cell set! once the
// call no longer fell back to the interpreter. The interpreter's CellSet is a
// plain cell_heap_ write; this entry matches it (tenant gate + workspace lock)
// while keeping aura_cell_set for the source-cited EDSL choke.
void aura_cell_set_jit_lang(int64_t cell_id, int64_t val) {
    aura_cell_set_checked(cell_id, val, aura_jit_owner_capability_tenant(),
                          aura_jit_owner_sandbox_mode());
}
void aura_cell_set(int64_t cell_id, int64_t val) {
    // Issue #4018: require Mutate before any g_cell_heap write (#3720 choke
    // parity with aura_hash_set). Soft/Off require_effect is a no-op when
    // owner is wired. Deny → no write (unlock not held yet).
    if (aura_jit_owner_require_effect(aura::compiler::security::kEffectMutate, "cell-set!") == 0)
        return;
    aura_cell_set_checked(cell_id, val, aura_jit_owner_capability_tenant(),
                          aura_jit_owner_sandbox_mode());
}
// === Pair runtime (unified PairSlot pointer-based storage) ===
// Phase 2: g_pair_slots stores pointers to PairSlot structs.
// NON_ESCAPING: PairSlot allocated from TL arena
// ESCAPED: PairSlot allocated from global heap
// Issue #5222: dotted rest parameter of a JIT/AOT-compiled variadic
// function. locals[start..start+count-1] are the trailing actual
// arguments; the frame's env prefix sits below `start`. Zero trailing
// arguments is the empty list, not fixnum 0.
extern "C" int64_t aura_pack_rest(int64_t* locals, int64_t start, int64_t count) {
    int64_t list = aura::compiler::types::kSpecialVoid;
    if (count < 0)
        count = 0;
    for (int64_t i = count - 1; i >= 0; --i) {
        list = aura_alloc_pair(locals[start + i], list);
        // #5518: the allocator signals exhaustion with void; do not build a
        // list whose spine is a non-pair.
        if (list == aura::compiler::types::kSpecialVoid)
            return list;
    }
    return list;
}
// Issue #5518 phase 2: root-mode collection seam (defined in runtime_ssot.cpp,
// the runtime SSOT library shared with the evaluator).
extern "C" std::uint32_t aura_pair_gc_armed();
extern "C" void aura_maybe_collect_pairs();
extern "C" void aura_maybe_collect_pairs_incremental();
extern "C" void aura_gc_note_pending_reclaim() noexcept;
// Issue #5518 phase 2: reclaimed heap slots. The sweep frees the slot after
// clearing its table cell; the same thread's next cons reuses it instead of
// bumping a fresh slab slot, so a reclaimed loop keeps its slab footprint
// flat. Bounded and allocation-free on purpose (the cons path is hot).
inline constexpr std::uint32_t kPairSlotFreeMax = 1024;
inline thread_local PairSlot* t_pair_slot_free[kPairSlotFreeMax];
inline thread_local std::uint32_t t_pair_slot_free_n = 0;
// Issue #5518: a single collection can free far more than 1024 slots
// (one per reclaimed pair). The TLS batch alone dropped the rest and
// the slab footprint grew 16 B per cons (1.6 GB at 10^8 cons). A shared
// pool behind the batch keeps every freed slot reusable; it only holds
// pointers to slabs that already exist, so it adds no allocation of
// its own.
inline std::mutex g_pair_slot_pool_mtx;
inline std::vector<PairSlot*> g_pair_slot_pool;
inline constexpr std::size_t kPairSlotPoolMax = 4u << 20;
// Issue #6161: lock-free empty probe. The cons hot path must not take
// g_pair_slot_pool_mtx when no slot has ever been returned.
inline std::atomic<std::size_t> g_pair_slot_pool_avail{0};
namespace {
    void pair_slot_pool_put(PairSlot* const* slots, std::uint32_t n) {
        if (n == 0)
            return;
        std::scoped_lock lock(g_pair_slot_pool_mtx);
        if (g_pair_slot_pool.size() >= kPairSlotPoolMax)
            return;
        const std::size_t put_n =
            std::min<std::size_t>(n, kPairSlotPoolMax - g_pair_slot_pool.size());
        g_pair_slot_pool.insert(g_pair_slot_pool.end(), slots, slots + put_n);
        g_pair_slot_pool_avail.store(g_pair_slot_pool.size(), std::memory_order_release);
    }
    std::uint32_t pair_slot_pool_get(PairSlot** out, std::uint32_t want) {
        std::scoped_lock lock(g_pair_slot_pool_mtx);
        const std::size_t n = std::min<std::size_t>(want, g_pair_slot_pool.size());
        if (n == 0) {
            g_pair_slot_pool_avail.store(0, std::memory_order_release);
            return 0;
        }
        std::copy(g_pair_slot_pool.end() - static_cast<std::ptrdiff_t>(n), g_pair_slot_pool.end(),
                  out);
        g_pair_slot_pool.resize(g_pair_slot_pool.size() - n);
        g_pair_slot_pool_avail.store(g_pair_slot_pool.size(), std::memory_order_release);
        return static_cast<std::uint32_t>(n);
    }
} // namespace
extern "C" void aura_pair_slot_free(PairSlot* slot) {
    if (slot == nullptr)
        return;
    if (t_pair_slot_free_n >= kPairSlotFreeMax) {
        pair_slot_pool_put(t_pair_slot_free, t_pair_slot_free_n);
        t_pair_slot_free_n = 0;
    }
    // n was just flushed to 0 when it hit kPairSlotFreeMax, so it is in range.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index)
    t_pair_slot_free[t_pair_slot_free_n++] = slot;
}
extern "C" void aura_pair_slot_pool_reserve(std::size_t additional) {
    if (additional == 0)
        return;
    std::scoped_lock lock(g_pair_slot_pool_mtx);
    const std::size_t target =
        std::min<std::size_t>(g_pair_slot_pool.size() + additional, kPairSlotPoolMax);
    if (target > g_pair_slot_pool.capacity())
        g_pair_slot_pool.reserve(target);
}
extern "C" void aura_pair_slot_free_batch(PairSlot* const* slots, std::size_t n) {
    if (slots == nullptr || n == 0)
        return;
    // Address the TLS batch through element pointers so the array never
    // implicitly decays, and copy by index so no pointer arithmetic is added.
    PairSlot** const tls_free = &t_pair_slot_free[0];
    std::size_t off = 0;
    while (off < n) {
        if (t_pair_slot_free_n >= kPairSlotFreeMax) {
            pair_slot_pool_put(tls_free, t_pair_slot_free_n);
            t_pair_slot_free_n = 0;
        }
        const std::size_t rem = n - off;
        if (t_pair_slot_free_n == 0 && rem >= kPairSlotFreeMax) {
            const auto take = static_cast<std::uint32_t>(
                std::min<std::size_t>(rem, std::numeric_limits<std::uint32_t>::max()));
            pair_slot_pool_put(&slots[off], take);
            off += take;
            continue;
        }
        const auto room = static_cast<std::size_t>(kPairSlotFreeMax - t_pair_slot_free_n);
        const auto take = static_cast<std::uint32_t>(std::min(rem, room));
        for (std::uint32_t i = 0; i < take; ++i)
            tls_free[t_pair_slot_free_n + i] = slots[off + i];
        t_pair_slot_free_n += take;
        off += take;
    }
}
extern "C" PairSlot* aura_pair_slot_take() {
    if (t_pair_slot_free_n == 0) {
        if (g_pair_slot_pool_avail.load(std::memory_order_acquire) == 0)
            return nullptr;
        t_pair_slot_free_n = pair_slot_pool_get(t_pair_slot_free, kPairSlotFreeMax);
        if (t_pair_slot_free_n == 0)
            return nullptr;
    }
    // n is non-zero here, and the free list never stores past kPairSlotFreeMax.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index)
    return t_pair_slot_free[--t_pair_slot_free_n];
}
extern "C" void aura_pair_slot_pool_scavenge() {
    if (t_pair_slot_free_n > 0) {
        pair_slot_pool_put(t_pair_slot_free, t_pair_slot_free_n);
        t_pair_slot_free_n = 0;
    }
    std::scoped_lock lock(g_pair_slot_pool_mtx);
    const std::size_t kept =
        aura_pair_slab_scavenge_slots(g_pair_slot_pool.data(), g_pair_slot_pool.size());
    g_pair_slot_pool.resize(kept);
    if (g_pair_slot_pool.capacity() > std::max<std::size_t>(::aura::scale::kSixtyFourK, kept * 2))
        g_pair_slot_pool.shrink_to_fit();
    g_pair_slot_pool_avail.store(g_pair_slot_pool.size(), std::memory_order_release);
}
static inline int64_t pair_capacity_error_value() noexcept {
    return aura::compiler::types::make_ref(aura::compiler::types::RefError, 0);
}
// Amortized incremental pair collection assist at the aura_alloc_pair seam.
// Factored out of aura_alloc_pair so that function stays compact: the #4057 tenant-stamp
// coverage check inspects a fixed window from the function start.
static inline void aura_pair_gc_assist(std::int64_t car, std::int64_t cdr) {
    static thread_local std::uint64_t allocs_a = 0;
    static thread_local std::uint64_t next_a = 0x40000u;
    const std::uint64_t cur = ++allocs_a;
    if (cur >= next_a) {
        // Root incoming car/cdr across the collection seam: the caller may
        // hold a freshly returned inner cons only in an argument register
        // (e.g. (cons (cons n n) acc)) before storing it to a frame slot.
        const std::int64_t pending_roots[2] = {car, cdr};
        aura_jit_frame_enter();
        aura_pair_roots_push(static_cast<const std::int64_t*>(pending_roots), 2);
        aura_maybe_collect_pairs_incremental();
        aura_pair_roots_pop();
        aura_jit_frame_leave();
        // Issue #5739 / #6288: keep idle stride at 256K so quiet workloads
        // never start premature cycles, and tighten to 32K only while an
        // incremental cycle is active so JIT sweep outpaces cons bursts.
        constexpr std::uint64_t kPairGcIdleStride = 0x40000u;
        constexpr std::uint64_t kPairGcActiveStride = 0x8000u;
        const std::uint64_t stride =
            aura_gc_scheduler_work_pending() ? kPairGcActiveStride : kPairGcIdleStride;
        next_a = cur + stride;
    }
}
int64_t aura_alloc_pair(int64_t car, int64_t cdr) {
    // Issue #6085 (G1): g_pair_slots lives on the shared heap; promote any
    // RequestArena-owned car/cdr before publishing the shared PairSlot.
    if ((aura_gc_barrier_load() & kAuraGcBarrierArena) != 0 &&
        aura_jit_ev_req_arena_promote_val != nullptr) {
        aura_jit_ev_req_arena_promote_val(car, "pair-set");
        aura_jit_ev_req_arena_promote_val(cdr, "pair-set");
    }
    // Issue #5518 phase 2: amortized collection from the allocation seam. Runs
    // BEFORE the id is claimed, so the pair being born here can never be swept
    // by the collection it triggers.
    if (aura_pair_gc_armed() != 0)
        aura_pair_gc_assist(car, cdr);
    // Issue #898: thread-local slab (one malloc per 64 pairs) and a
    // release publish into the non-moving segment table. No workspace
    // write lock on this path. The slab is linked once for process-exit
    // free; it is not pushed onto g_owned_pair_slots_.
    auto* slot = aura_pair_slot_take();
    if (!slot)
        slot = aura_pair_tls_bump();
    if (slot == nullptr)
        return pair_capacity_error_value();
    slot->car = car;
    slot->cdr = cdr;
    const int64_t id = g_pair_slots.push_back(slot);
    if (id < 0)
        return pair_capacity_error_value();
    // Issue #4057: stamp the owning principal parallel to the slot — the same
    // owner hook the closure table stamps (#4036). set-car!/set-cdr! compare
    // this stamp against the caller principal under the production face
    // before writing the process-level slot (index space is process-shared,
    // so a foreign tenant's JIT pair can land at idx >= pairs_.size()).
    // push_back already cleared a stale stamp to 0 before the pointer store.
    g_pair_slot_tenants[static_cast<std::size_t>(id)] = aura_jit_owner_capability_tenant();
    return (id << 6) | 1; // #4567: evaluator pair tag
}
int64_t aura_pair_car(int64_t pair_val) {
    // Issue #157 Phase 1: the read lock lives in the checked seam so
    // concurrent readers still share it and writers still exclude them.
    // Issue #4441: OpCar's slow path and the non-L2 arm call this symbol.
    // Same owner-stamp compare as pair_field_locked (#4093). Soft/Off
    // stays inside jit_tenant_gate_armed and does not read the stamp array.
    return aura_pair_car_checked(pair_val, aura_jit_owner_capability_tenant(),
                                 aura_jit_owner_sandbox_mode());
}
int64_t aura_pair_cdr(int64_t pair_val) {
    // Issue #157 Phase 1: read lock, same as aura_pair_car.
    // Issue #4441: OpCdr slow path and the non-L2 arm.
    return aura_pair_cdr_checked(pair_val, aura_jit_owner_capability_tenant(),
                                 aura_jit_owner_sandbox_mode());
}
// Arena-based pair allocation (for NON_ESCAPING pairs, Phase 2)
// Allocates PairSlot from TL arena instead of global heap.
int64_t aura_alloc_pair_arena(int64_t car, int64_t cdr) {
    // Issue #898: arena memory stays on the TL arena (not the heap slab).
    // Publish is the same lock-free segment store as aura_alloc_pair.
    auto* slot = (PairSlot*)tl_arena_alloc(&g_tl_arena, sizeof(PairSlot), alignof(PairSlot));
    if (!slot)
        return pair_capacity_error_value();
    slot->car = car;
    slot->cdr = cdr;
    const int64_t id = g_pair_slots.push_back(slot);
    if (id < 0)
        return pair_capacity_error_value();
    // Issue #5518: inside an arena scope the id can be handed back at pop.
    aura_note_arena_pair(id, slot);
    // Issue #4057: same owner-principal stamp as aura_alloc_pair — the arena
    // path publishes into the same process-shared index space.
    g_pair_slot_tenants[static_cast<std::size_t>(id)] = aura_jit_owner_capability_tenant();
    return (id << 6) | 1; // #4567: evaluator pair tag
}
// Issue #4093: explicit-tenant pair alloc seam (same #4036 rationale as
// aura_alloc_closure_tenant — light-link binaries shadow the strong owner
// hook, so tests stamp the owning principal directly). Same g_pair_slots
// publish + g_pair_slot_tenants stamp point as aura_alloc_pair; not a
// second capability model.
extern "C" int64_t aura_alloc_pair_tenant(int64_t car, int64_t cdr, int64_t owner_tenant) {
    // Issue #6085 (G1): promote RequestArena-owned car/cdr before publishing.
    if ((aura_gc_barrier_load() & kAuraGcBarrierArena) != 0 &&
        aura_jit_ev_req_arena_promote_val != nullptr) {
        aura_jit_ev_req_arena_promote_val(car, "pair-set");
        aura_jit_ev_req_arena_promote_val(cdr, "pair-set");
    }
    // Same slab + segment publish as aura_alloc_pair (#898). The explicit
    // owner replaces the hook stamp; this is not a second capability model.
    auto* slot = aura_pair_tls_bump();
    if (!slot)
        return pair_capacity_error_value();
    slot->car = car;
    slot->cdr = cdr;
    const int64_t id = g_pair_slots.push_back(slot);
    if (id < 0)
        return pair_capacity_error_value();
    g_pair_slot_tenants[static_cast<std::size_t>(id)] = static_cast<std::uint64_t>(owner_tenant);
    return (id << 6) | 1; // #4567: evaluator pair tag
}
// Issue #5531: hot metric RMW. The production pack compiles it out.
// RelWithDebInfo defines AURA_PRODUCTION_PACK and not NDEBUG, so this
// gate does not also require NDEBUG (unlike AURA_PCV_NOTE).
// AURA_JIT_HOT_METRICS restores the bump. The pair load and the tenant
// gate stay. aura_test_objects is not the pack, so unit tests still bump.
#if defined(AURA_PRODUCTION_PACK) && !defined(AURA_JIT_HOT_METRICS)
#define AURA_JIT_HOT_ADD(atom) ((void)0)
#else
#define AURA_JIT_HOT_ADD(atom) (atom).fetch_add(1, std::memory_order_relaxed)
#endif
// L2 specialization: "unchecked" pair access (shape already verified).
//
// Issue #1710 (P0): a raw index into a reallocating vector was a silent
// UAF when alloc_pair grew g_pair_slots under a reader. Issue #898 makes
// the table segmented and non-moving: the slot cell is an acquire load,
// so this path does not take the workspace read lock. Still:
//   1) optional TLS stamp vs live defuse_version drift → fallback metric
//   2) bounds + null-slot check before dereference
// On OOB/null, return 0 (same as aura_pair_car) and bump fallback.
// Issue #5781: a null cell below the JIT base is an evaluator pair
// (pairs_ index, cell left empty — #5631), not a miss. That read is
// eval_pair_field_below_jit.
//
// The shape check (SHAPE_PAIR) is still required at the call site —
// pair_val should be a pair reference, not a fixnum/void.
//
// Issue #5781: installed by the evaluator. A light-link test that never
// builds an Evaluator leaves this null and keeps the old miss (0).
using EvalPairFieldFn = int (*)(std::uint64_t id, int want_car, std::int64_t* out);
static std::atomic<EvalPairFieldFn> g_eval_pair_field{nullptr};
extern "C" void aura_set_eval_pair_field_fn(EvalPairFieldFn fn) noexcept {
    g_eval_pair_field.store(fn, std::memory_order_release);
}
extern "C" std::uint64_t aura_pair_jit_base();
static bool eval_pair_field_below_jit(std::uint64_t id, bool want_car, std::int64_t* out) {
    if (id >= aura_pair_jit_base())
        return false;
    auto* read = g_eval_pair_field.load(std::memory_order_acquire);
    if (read == nullptr || out == nullptr)
        return false;
    return read(id, want_car ? 1 : 0, out) != 0;
}
static int64_t pair_field_locked(int64_t pair_val, bool want_car, const char* op,
                                 std::uint64_t caller_tenant, int sandbox_mode) {
    const uint64_t id = static_cast<uint64_t>(pair_val >> 6); // #4567
    if (id >= g_pair_slots.size() || g_pair_slots[id] == nullptr) {
        // Evaluator cons/list: live field, including a real fixnum 0.
        std::int64_t eval_field = 0;
        if (eval_pair_field_below_jit(id, want_car, &eval_field))
            return eval_field;
        // OOB / null is the cold miss. Issue #5531 still keeps it off the
        // production shared line; the returned 0 is unchanged.
        AURA_JIT_HOT_ADD(g_unchecked_pair_fallback_total);
        return 0;
    }
    // Issue #4093: the JIT field read consults the same g_pair_slot_tenants
    // stamp set-car!/set-cdr! compare (#4057) — the production face refuses
    // a foreign / Strict-MT-unstamped slot with the OOB default (0) and the
    // deny fired through check_workspace_isolation. Issue #4441: the slow
    // path and the non-L2 arm (aura_pair_car / aura_pair_cdr) use this
    // helper too. Face probe precedes the stamp load (Soft/Off zero-cost
    // contract — the array is never read).
    if (jit_tenant_gate_armed(sandbox_mode)) {
        const std::uint64_t slot_tenant =
            (id < g_pair_slot_tenants.size()) ? g_pair_slot_tenants[id] : std::uint64_t{0};
        if (jit_tenant_gate(slot_tenant, caller_tenant, op))
            return 0;
    }
    return want_car ? g_pair_slots[id]->car : g_pair_slots[id]->cdr;
}
// Issue #4571 (L2): once per JIT activation of a function that reads
// pairs. Nonzero when the #4093 tenant gate is not armed for the current
// owner, so the inline car/cdr may read the slot without the stamp
// compare (the Soft/Off zero-cost contract). Armed (production face /
// Strict / multi-tenant) → 0 and every access keeps the aura_pair_car
// call with its gate.
extern "C" int64_t aura_jit_pair_inline_ok() {
    return jit_tenant_gate_armed(aura_jit_owner_sandbox_mode()) ? 0 : 1;
}
// Issue #4441: explicit-context slow-path pair field read (#4036 seam
// shape — light-link binaries shadow the owner hooks; tests pass
// caller/face). aura_pair_car / aura_pair_cdr delegate here with the
// owner hooks. Same pair_field_locked body as the L2 fast path.
extern "C" int64_t aura_pair_car_checked(int64_t pair_val, std::uint64_t caller_tenant,
                                         int sandbox_mode) {
    // Issue #898: acquire-load of a non-moving segment cell. No read lock.
    return pair_field_locked(pair_val, /*want_car=*/true, "pair-car", caller_tenant, sandbox_mode);
}
extern "C" int64_t aura_pair_cdr_checked(int64_t pair_val, std::uint64_t caller_tenant,
                                         int sandbox_mode) {
    // Issue #898: same lock-free acquire load as aura_pair_car_checked.
    return pair_field_locked(pair_val, /*want_car=*/false, "pair-cdr", caller_tenant, sandbox_mode);
}
// Issue #4093: explicit-context unchecked pair field read (#4036 seam shape
// — light-link binaries shadow the owner hooks; tests pass caller/face).
extern "C" int64_t aura_pair_car_unchecked_checked(int64_t pair_val, std::uint64_t caller_tenant,
                                                   int sandbox_mode) {
    AURA_JIT_HOT_ADD(g_workspace_unchecked_fastpath_count);
    // Issue #1710: if L2 stamped a defuse version and it drifted, count
    // fallback (still take lock+bounds — no nested re-entry to car).
    if (g_tls_pair_l2_defuse_stamp != UINT64_MAX) {
        const auto cur = aura_get_defuse_version();
        if (cur != g_tls_pair_l2_defuse_stamp)
            AURA_JIT_HOT_ADD(g_unchecked_pair_fallback_total);
    }
    // Issue #898: segment cell is an acquire load; no workspace read lock.
    return pair_field_locked(pair_val, /*want_car=*/true, "pair-car", caller_tenant, sandbox_mode);
}
int64_t aura_pair_car_unchecked(int64_t pair_val) {
    AURA_JIT_HOT_ADD(g_workspace_unchecked_fastpath_count);
    // Issue #1710: if L2 stamped a defuse version and it drifted, count
    // fallback (still take lock+bounds — no nested re-entry to car).
    if (g_tls_pair_l2_defuse_stamp != UINT64_MAX) {
        const auto cur = aura_get_defuse_version();
        if (cur != g_tls_pair_l2_defuse_stamp)
            AURA_JIT_HOT_ADD(g_unchecked_pair_fallback_total);
    }
    // Issue #898: segment cell is an acquire load; no workspace read lock.
    return pair_field_locked(pair_val, /*want_car=*/true, "pair-car",
                             aura_jit_owner_capability_tenant(), aura_jit_owner_sandbox_mode());
}
int64_t aura_pair_cdr_unchecked(int64_t pair_val) {
    AURA_JIT_HOT_ADD(g_workspace_unchecked_fastpath_count);
    if (g_tls_pair_l2_defuse_stamp != UINT64_MAX) {
        const auto cur = aura_get_defuse_version();
        if (cur != g_tls_pair_l2_defuse_stamp)
            AURA_JIT_HOT_ADD(g_unchecked_pair_fallback_total);
    }
    // Issue #898: segment cell is an acquire load; no workspace read lock.
    return pair_field_locked(pair_val, /*want_car=*/false, "pair-cdr",
                             aura_jit_owner_capability_tenant(), aura_jit_owner_sandbox_mode());
}
// === Primitive call bridge ===
// Global dispatcher function pointer — set by service.ixx to wrap evaluator primitives
static int64_t (*g_prim_dispatcher)(int64_t slot, int64_t* args, int32_t argc) = nullptr;
// Issue #114: counters for JIT observability. These are exposed
// via `aura_prim_counters()` for telemetry. All atomic; relaxed
// memory order is fine (we don't read-modify-write sequences
// across these, just statistical counters).
static std::atomic<uint64_t> g_prim_call_count{0};
static std::atomic<uint64_t> g_prim_call_total_ns{0};
void aura_set_prim_dispatcher(int64_t (*fn)(int64_t, int64_t*, int32_t)) {
    // Issue #157 Phase 1: write lock — g_prim_dispatcher is a
    // function pointer that aura_prim_call reads concurrently.
    // The non-atomic write races with the read on weakly-ordered
    // architectures. The write lock ensures the read in
    // aura_prim_call sees either the old or new pointer, never
    // a half-written one. (Future optimization: make
    // g_prim_dispatcher std::atomic<void*> with release/acquire
    // and skip the lock.)
    aura_lock_workspace_write();
    g_prim_dispatcher = fn;
    aura_unlock_workspace_write();
}
// Issue #2576: N-arg PrimCall ABI.
//   int64_t aura_prim_call(int64_t slot, int64_t* args, int64_t count);
// JIT packs consecutive frame locals into a stack buffer and passes
// the pointer. Caps argc so a corrupt count cannot overrun a fixed
// scratch used by AOT stubs; real args beyond the cap are dropped
// only at the safety limit (not silently zero-filled as the old
// binary ABI did for arg2+).
//
// Max matches typical varargs prims (string-append, format-like).
// Above the cap: clamp + still call (partial) — prefer over crash.
// Issue #6200: variadic primitives such as string-append legitimately exceed
// 32 arguments (e.g. 49-arg music-emit); raise safety clamp to 1024 so valid
// calls are never silently truncated while corrupt counts remain bounded.
static constexpr int32_t kAuraPrimCallMaxArgs = 1024;
int64_t aura_prim_call(int64_t slot, int64_t* args, int64_t count) {
    // Issue #157 Phase 1: read lock — read of g_prim_dispatcher
    // races with aura_set_prim_dispatcher. The dispatcher function
    // itself is the FFI boundary into the evaluator (where the
    // mutating primitives re-acquire the lock); the read lock here
    // ensures the pointer load is exclusive vs the writer.
    //
    // Issue #114: profile the slow-path primitive call. This is
    // the FFI boundary the JIT crosses for primitives that don't
    // have a specialized inlined fast path. The two atomic stores
    // are independent so we use relaxed ordering.
    // Issue #5531: sample 1/64 on this thread. The flushed sample is
    // scaled by the stride so prim_calls / prim_avg_ns stay a rate.
    // The read lock stays (Issue #157): it protects g_prim_dispatcher.
    aura_lock_workspace_read();
    static thread_local std::uint32_t prim_call_sample_n = 0;
    constexpr std::uint32_t kPrimCallSampleStride = 64;
    const bool prim_sample = (++prim_call_sample_n & (kPrimCallSampleStride - 1u)) == 0u;
    const auto t0 =
        prim_sample ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    int64_t result = 0;
    if (g_prim_dispatcher) {
        int32_t safe_count = static_cast<int32_t>(count);
        if (safe_count < 0)
            safe_count = 0;
        if (safe_count > kAuraPrimCallMaxArgs)
            safe_count = kAuraPrimCallMaxArgs;
        // Null args with positive count → empty call (defensive).
        int64_t empty = 0;
        int64_t* pass = (args && safe_count > 0) ? args : &empty;
        if (!args || safe_count == 0)
            safe_count = 0;
        result = g_prim_dispatcher(slot, pass, safe_count);
    }
    if (prim_sample) {
        const auto t1 = std::chrono::steady_clock::now();
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count();
        g_prim_call_count.fetch_add(kPrimCallSampleStride, std::memory_order_relaxed);
        g_prim_call_total_ns.fetch_add(static_cast<uint64_t>(ns) * kPrimCallSampleStride,
                                       std::memory_order_relaxed);
    }
    aura_unlock_workspace_read();
    return result;
}
// Issue #114: accessors for the primitive-call counters (read by
// the JIT metrics snapshot).
uint64_t aura_prim_call_count() {
    return g_prim_call_count.load(std::memory_order_relaxed);
}
uint64_t aura_prim_call_total_ns() {
    return g_prim_call_total_ns.load(std::memory_order_relaxed);
}
static int64_t (*g_hash_set_fn)(int64_t hash, int64_t key, int64_t val) = nullptr;
// Issue #157 Phase 2: hash runtime (aura_hash_ref / aura_hash_set /
// aura_hash_remove + aura_hash_get_flat_table + FlatHashTable::rebuild)
// reads/writes g_hash_tables[hidx] and the FlatHashTable internals
// (metadata, keys, values arrays) without any locking. The hash set
// also writes to a flat region that can be rebuilt (resize) at any
// time. JIT inlined OpHashRef/OpHashSet/OpHashRemove (aura_jit.cpp:949+)
// reads the same regions via GEP from the FlatHashTable pointer. Two
// concurrent read+rebuild can produce torn reads.
//
// Phase 2 fix: wrap with aura_lock_workspace_read / aura_lock_workspace_write
// (set: write; ref/remove: read; rebuild: write). Telemetry already in
// place via g_workspace_mtx_bypass_count.
// Hash-ref: (hash-ref hash key) → value or void
// Issue #4093: explicit-context hash read (#4036 seam shape — light-link
// test binaries shadow the strong owner hooks with weak fail-closed stubs,
// so tests drive caller/face explicitly; same body the production ABI runs).
extern "C" int64_t aura_hash_ref_checked(int64_t hash_val, int64_t key_val,
                                         std::uint64_t caller_tenant, int sandbox_mode) {
    // Issue #157 Phase 2: read lock — read g_hash_tables[hidx]
    // and the FlatHashTable internals (metadata, keys, values
    // arrays). A concurrent aura_hash_set / aura_hash_remove /
    // FlatHashTable::rebuild would race without the lock.
    aura_lock_workspace_read();
    int64_t result = 11; // void sentinel (not found)
    const auto hidx = static_cast<std::size_t>(static_cast<uint64_t>(hash_val) >> 6u);
    const std::scoped_lock lock(aura_hash_registry_mutex(), aura_hash_shard_mutex(hidx));
    if (hidx < g_hash_tables.size() && g_hash_tables[hidx]) {
        // Issue #4093: production-face tenant gate on the read — a foreign
        // (or Strict/MT-unstamped) table reads as the not-found sentinel
        // (11) with the deny emitted through check_workspace_isolation.
        // Face probe precedes the stamp load (Soft/Off zero-cost contract).
        if (jit_tenant_gate_armed(sandbox_mode)) {
            const std::uint64_t slot_tenant =
                (hidx < g_hash_tenants.size()) ? g_hash_tenants[hidx] : 0;
            if (jit_tenant_gate(slot_tenant, caller_tenant, "hash-ref")) {
                aura_unlock_workspace_read();
                return result;
            }
        }
        auto* ht = g_hash_tables[hidx];
        auto meta = ht->metadata();
        auto keys = ht->keys();
        auto vals = ht->values();
        uint64_t cap = ht->capacity;
        uint64_t h = splitmix64_hash(key_val);
        for (uint64_t i = 0; i < cap; ++i) {
            uint64_t slot = probe_slot(h, i, cap);
            uint8_t m = meta[slot];
            if (m == HASH_EMPTY)
                break; // not found, void sentinel
            if (m == HASH_OCCUPIED && keys[slot] == key_val) {
                result = vals[slot];
                break;
            }
            // HASH_TOMBSTONE: keep probing
        }
    }
    aura_unlock_workspace_read();
    return result;
}
int64_t aura_hash_ref(int64_t hash_val, int64_t key_val) {
    return aura_hash_ref_checked(hash_val, key_val, aura_jit_owner_capability_tenant(),
                                 aura_jit_owner_sandbox_mode());
}
// Issue #6070 follow-up: hash-ref / hash-has-key? dispatched from JIT native
// code must probe JIT-layout entries (splitmix64 + 0x80) before the evaluator
// primitive (FNV + fingerprint) runs. Tables can be mixed: OpHashSet writes
// JIT layout while the evaluator's `hash` / `hash-set!` writes FNV layout.
// String comparison is lock-free (paged JIT string slots), matching
// aura_hash_key_eq without nesting the string pool lock under workspace read.
static bool jit_layout_key_eq(int64_t stored_key, int64_t search_key) noexcept {
    if (stored_key == search_key)
        return true;
    using aura::compiler::types::is_string_v2_hot;
    using aura::compiler::types::string_idx_raw_v2;
    if (!is_string_v2_hot(stored_key) || !is_string_v2_hot(search_key))
        return false;
    const auto stored_idx = static_cast<std::size_t>(string_idx_raw_v2(stored_key));
    const auto search_idx = static_cast<std::size_t>(string_idx_raw_v2(search_key));
    const std::size_t pool_size = g_string_pool_size.load(std::memory_order_acquire);
    if (stored_idx >= pool_size || search_idx >= pool_size)
        return false;
    const auto* stored_slot = jit_string_slot_ptr(stored_idx);
    const auto* query_slot = jit_string_slot_ptr(search_idx);
    if (stored_slot == nullptr || query_slot == nullptr)
        return false;
    return stored_slot->text == query_slot->text;
}
extern "C" int aura_hash_lookup_jit_layout(int64_t hash_val, int64_t key_val, const char* op_name,
                                           int64_t* out_val) {
    if (out_val == nullptr || !hash_ref_operand_is_hash(hash_val))
        return 0;
    const std::uint64_t caller_tenant = aura_jit_owner_capability_tenant();
    const int sandbox_mode = aura_jit_owner_sandbox_mode();
    aura_lock_workspace_read();
    int found = 0;
    const auto hidx = static_cast<std::size_t>(static_cast<uint64_t>(hash_val) >> 6u);
    const std::scoped_lock lock(aura_hash_registry_mutex(), aura_hash_shard_mutex(hidx));
    if (hidx < g_hash_tables.size() && g_hash_tables[hidx]) {
        if (jit_tenant_gate_armed(sandbox_mode)) {
            const std::uint64_t slot_tenant =
                (hidx < g_hash_tenants.size()) ? g_hash_tenants[hidx] : 0;
            if (jit_tenant_gate(slot_tenant, caller_tenant, op_name ? op_name : "hash-ref")) {
                aura_unlock_workspace_read();
                return 0;
            }
        }
        auto* table = g_hash_tables[hidx];
        auto meta = table->metadata();
        auto keys = table->keys();
        auto vals = table->values();
        const uint64_t capacity = table->capacity;
        const uint64_t key_hash = splitmix64_hash(key_val);
        for (uint64_t probe_step = 0; probe_step < capacity; ++probe_step) {
            const uint64_t slot = probe_slot(key_hash, probe_step, capacity);
            const uint8_t meta_byte = meta[slot];
            if (meta_byte == HASH_EMPTY)
                break;
            if (meta_byte == HASH_OCCUPIED && jit_layout_key_eq(keys[slot], key_val)) {
                *out_val = vals[slot];
                found = 1;
                break;
            }
        }
    }
    aura_unlock_workspace_read();
    return found;
}
// Issue #4855: the JIT's inline hash-ref (aura_jit.cpp OpHashRef) answers a
// missing key with the void sentinel; the hash-ref primitive RAISES an
// error that names the key. The evaluator wires a hook that mints the same
// error value, so the eval, IR and JIT faces agree. Unwired (AOT /
// light-link) keeps the void sentinel.
struct JitHashMissErrorHook {
    int64_t (*fn)(void*, int64_t) = nullptr;
    void* user = nullptr;
};
inline std::mutex g_hash_miss_error_mtx;
inline JitHashMissErrorHook g_hash_miss_error;
extern "C" void aura_set_jit_hash_miss_error(int64_t (*hook)(void*, int64_t), void* user) {
    std::scoped_lock lock(g_hash_miss_error_mtx);
    g_hash_miss_error = {hook, user};
}
extern "C" int64_t aura_hash_ref_miss_error(int64_t key_val) {
    int64_t (*fn)(void*, int64_t) = nullptr;
    void* user = nullptr;
    {
        std::scoped_lock lock(g_hash_miss_error_mtx);
        fn = g_hash_miss_error.fn;
        user = g_hash_miss_error.user;
    }
    if (!fn)
        return 11; // void sentinel (unwired owner)
    return fn(user, key_val);
}
struct JitFixnumOverflowHook {
    int64_t (*hook)(void*) = nullptr;
    void* user = nullptr;
};
inline std::mutex g_fixnum_overflow_mtx;
inline JitFixnumOverflowHook g_fixnum_overflow;
extern "C" void aura_set_jit_fixnum_overflow(int64_t (*hook)(void*), void* user) {
    std::scoped_lock lock(g_fixnum_overflow_mtx);
    g_fixnum_overflow = {hook, user};
}
extern "C" int64_t aura_fixnum_overflow_error(void) {
    int64_t (*hook)(void*) = nullptr;
    void* user = nullptr;
    {
        std::scoped_lock lock(g_fixnum_overflow_mtx);
        hook = g_fixnum_overflow.hook;
        user = g_fixnum_overflow.user;
    }
    if (hook == nullptr)
        return aura::compiler::types::make_ref(aura::compiler::types::RefError, 0);
    return hook(user);
}
// Issue #5933: a failed cast mints the evaluator's TypeError value with
// the expected/got blame. Unwired (AOT / light link) → generic RefError.
struct JitCastErrorHook {
    int64_t (*hook)(void*, int64_t, int64_t, int64_t) = nullptr;
    void* user = nullptr;
};
inline std::mutex g_cast_error_mtx;
inline JitCastErrorHook g_cast_error;
extern "C" void aura_set_jit_cast_error(int64_t (*hook)(void*, int64_t, int64_t, int64_t),
                                        void* user) {
    std::scoped_lock lock(g_cast_error_mtx);
    g_cast_error = {hook, user};
}
extern "C" int64_t aura_cast_boundary_error(int64_t type_tag, int64_t blame, int64_t value) {
    int64_t (*hook)(void*, int64_t, int64_t, int64_t) = nullptr;
    void* user = nullptr;
    {
        std::scoped_lock lock(g_cast_error_mtx);
        hook = g_cast_error.hook;
        user = g_cast_error.user;
    }
    if (hook == nullptr)
        return aura::compiler::types::make_ref(aura::compiler::types::RefError, 0);
    return hook(user, type_tag, blame, value);
}
// Issue #5940: non-numeric arithmetic operand. The hook builds the same
// TypeError text the interpreter's arithmetic primitives produce.
struct JitArithErrorHook {
    int64_t (*hook)(void*, int64_t, int64_t, int64_t, int64_t) = nullptr;
    void* user = nullptr;
};
inline std::mutex g_arith_error_mtx;
inline JitArithErrorHook g_arith_error;
extern "C" void aura_set_jit_arith_error(int64_t (*hook)(void*, int64_t, int64_t, int64_t, int64_t),
                                         void* user) {
    std::scoped_lock lock(g_arith_error_mtx);
    g_arith_error = {hook, user};
}
extern "C" int64_t aura_jit_arith_type_error(int64_t op_kind, int64_t lhs, int64_t rhs,
                                             int64_t blame) {
    int64_t (*hook)(void*, int64_t, int64_t, int64_t, int64_t) = nullptr;
    void* user = nullptr;
    {
        std::scoped_lock lock(g_arith_error_mtx);
        hook = g_arith_error.hook;
        user = g_arith_error.user;
    }
    if (hook == nullptr)
        return aura::compiler::types::make_ref(aura::compiler::types::RefError, 0);
    return hook(user, op_kind, lhs, rhs, blame);
}
// Issue #5558: IR `Local` with operands[2]==1 unwraps an Error to the cause
// the tree walker binds in catch. The host JIT has no evaluator in the
// instruction, so the owner installs this hook. Unwired copies the word.
struct JitErrorCauseHook {
    int64_t (*hook)(void*, int64_t) = nullptr;
    void* user = nullptr;
};
inline std::mutex g_error_cause_mtx;
inline JitErrorCauseHook g_error_cause;
extern "C" void aura_set_jit_error_cause(int64_t (*hook)(void*, int64_t), void* user) {
    std::scoped_lock lock(g_error_cause_mtx);
    g_error_cause = {hook, user};
}
extern "C" int64_t aura_jit_error_cause(int64_t val) {
    int64_t (*hook)(void*, int64_t) = nullptr;
    void* user = nullptr;
    {
        std::scoped_lock lock(g_error_cause_mtx);
        hook = g_error_cause.hook;
        user = g_error_cause.user;
    }
    if (hook == nullptr)
        return val;
    return hook(user, val);
}
static int64_t (*g_hash_str_convert_fn)(int64_t) = nullptr;
extern "C" void aura_set_hash_str_convert_callback(int64_t (*fn)(int64_t)) {
    // Issue #1312 (P0): synchronize callback pointer with hash path readers.
    aura_lock_workspace_write();
    g_hash_str_convert_fn = fn;
    aura_unlock_workspace_write();
}
// Issue #3720 / #4018: aura_jit_owner_require_effect declared above
// aura_cell_set (same owner as aura_jit_prim_dispatch).
extern "C" void aura_jit_ev_req_arena_promote_hash(std::uint64_t hidx, std::int64_t raw_key,
                                                   std::int64_t raw_val) __attribute__((weak));
// Issue #4093: explicit-context hash write — the #3720 Mutate choke stays in
// the production wrapper (hook-driven); the checked seam isolates the
// owner-compare semantics for light-link tests.
extern "C" int64_t aura_hash_set_checked(int64_t hash_val, int64_t pair_val,
                                         std::uint64_t caller_tenant, int sandbox_mode) {
    const auto barrier = aura_gc_barrier_load();
    if ((barrier & kAuraGcBarrierArena) != 0 && aura_jit_ev_req_arena_promote_hash != nullptr) {
        const auto hidx_p = static_cast<std::uint64_t>(static_cast<uint64_t>(hash_val) >> 6u);
        const int64_t pk = aura_pair_car(pair_val);
        const int64_t pv = aura_pair_cdr(pair_val);
        aura_jit_ev_req_arena_promote_hash(hidx_p, pk, pv);
    }
    // Issue #157 Phase 2: write lock — writes g_hash_tables[hidx]
    // and the FlatHashTable internals (resize via rebuild,
    // metadata, keys, values mutations). Must be exclusive vs
    // concurrent aura_hash_ref / aura_hash_remove.
    aura_lock_workspace_write();
    const auto hidx_shard = static_cast<std::size_t>(static_cast<uint64_t>(hash_val) >> 6u);
    const std::scoped_lock lock(aura_hash_registry_mutex(), aura_hash_shard_mutex(hidx_shard));
    // Issue #4093: Mutate stays the write choke (#3720) in the production
    // wrapper; it does not replace the owner compare — the production-face
    // tenant gate on the hash id runs after the grant passes and skips the
    // write on a foreign / Strict-MT-unstamped table (deny fired via
    // check_workspace_isolation, table unchanged). Face probe precedes the
    // stamp load (Soft/Off zero-cost contract).
    if (jit_tenant_gate_armed(sandbox_mode)) {
        const auto hidx_gate = static_cast<std::size_t>(static_cast<uint64_t>(hash_val) >> 6u);
        const std::uint64_t slot_tenant =
            (hidx_gate < g_hash_tenants.size()) ? g_hash_tenants[hidx_gate] : 0;
        if (jit_tenant_gate(slot_tenant, caller_tenant, "hash-set!")) {
            aura_unlock_workspace_write();
            return 0;
        }
    }
    uint64_t id = static_cast<uint64_t>(pair_val >> 6); // #4567
    if (id < g_pair_slots.size() && g_pair_slots[id]) {
        int64_t key = g_pair_slots[id]->car;
        // Key stored as-is (JIT encoding). aura_hash_key_eq handles comparison
        // for both fixnum and string keys via g_string_pool content comparison.
        int64_t val = g_pair_slots[id]->cdr;
        auto hidx = static_cast<std::size_t>(static_cast<uint64_t>(hash_val) >> 6u);
        if (hidx < g_hash_tables.size() && g_hash_tables[hidx]) {
            auto* ht = g_hash_tables[hidx];
            // Issue #136: auto-rebuild when load factor exceeds 0.7.
            // Linear probing degrades quickly past 0.7 — the average
            // probe distance grows. Doubling capacity halves the
            // load factor and keeps lookups O(1) on average. The
            // rebuild also clears tombstones (which would otherwise
            // accumulate across remove+insert cycles).
            // Issue #6126: include tombstones in the 0.7 load factor check;
            // rehash at same capacity when live size is still below 0.7.
            const uint64_t used = ht->size + ht->tombstones();
            if (used * 10 > ht->capacity * 7) {
                uint64_t new_cap =
                    (ht->size * 10 > ht->capacity * 7) ? (ht->capacity * 2) : ht->capacity;
                if (new_cap < 8)
                    new_cap = 8;
                // Issue #4571: publish the rebuilt block (write lock held);
                // no in-place overwrite. The old block is not freed — same
                // policy as the evaluator hash-set! grow
                // (destroy_old_on_grow=false): OpHashRef drops the read
                // lock around aura_hash_key_eq while holding the pointer.
                if (auto* grown = ht->rebuild(new_cap)) {
                    // Issue #5519: retire, do not leak; a reader may still
                    // hold the old block outside the read lock.
                    aura_retire_hash_table(ht);
                    g_hash_tables[hidx] = grown;
                    ht = grown;
                }
            }
            auto meta = ht->metadata();
            auto keys = ht->keys();
            auto vals = ht->values();
            uint64_t cap = ht->capacity;
            uint64_t h = splitmix64_hash(key);
            uint64_t first_tombstone = cap;
            for (uint64_t i = 0; i < cap; ++i) {
                uint64_t slot = probe_slot(h, i, cap);
                uint8_t m = meta[slot];
                if (m == HASH_OCCUPIED) {
                    if (keys[slot] == key) {
                        if ((barrier & kAuraGcBarrierSatb) != 0)
                            aura_gc_satb_record_slow(vals[slot]);
                        vals[slot] = val;
                        if ((barrier & kAuraGcBarrierCard) != 0 &&
                            (!gc_raw_is_no_pointer_imm(key) || !gc_raw_is_no_pointer_imm(val)))
                            aura_gc_card_record_hash(hidx);
                        aura_hash_note_kv_layout(hidx, key, val);
                        aura_unlock_workspace_write();
                        return 0; // updated existing
                    }
                } else if (m == HASH_TOMBSTONE) {
                    if (first_tombstone >= cap)
                        first_tombstone = slot;
                } else {
                    // HASH_EMPTY: insert here (using first tombstone if seen,
                    // so tombstones get filled and probe sequences stay short).
                    const bool reused_tombstone = (first_tombstone < cap);
                    uint64_t use_slot = reused_tombstone ? first_tombstone : slot;
                    meta[use_slot] = HASH_OCCUPIED;
                    keys[use_slot] = key;
                    vals[use_slot] = val;
                    ++ht->size;
                    if (reused_tombstone && ht->tombstones() > 0)
                        --ht->tombstones();
                    if ((barrier & kAuraGcBarrierCard) != 0 &&
                        (!gc_raw_is_no_pointer_imm(key) || !gc_raw_is_no_pointer_imm(val)))
                        aura_gc_card_record_hash(hidx);
                    aura_hash_note_kv_layout(hidx, key, val);
                    aura_unlock_workspace_write();
                    return 0;
                }
            }
            // Table full — no empty slot found in the probe sequence.
            // This shouldn't happen with the auto-rebuild above
            // (which keeps load < 0.7), but if it does, fall through
            // silently rather than corrupt the table.
        }
    }
    aura_unlock_workspace_write();
    return 0;
}
int64_t aura_hash_set(int64_t hash_val, int64_t pair_val) {
    // Issue #3720: require Mutate before any g_hash_tables write. Soft/Off
    // require_effect is a no-op (owner still must be wired — same fail-closed
    // as PrimCall null-owner). Deny → unlock not held yet, zero write.
    // Issue #5190: an unpublished local table skips that grant inside
    // require_effect. The choke call stays so a published table still needs
    // Mutate. The tenant gate in the checked body is unchanged.
    aura_hash_mutate_operand_push(hash_val);
    struct Pop {
        ~Pop() { aura_hash_mutate_operand_pop(); }
    } pop;
    if (aura_jit_owner_require_effect(aura::compiler::security::kEffectMutate, "hash-set!") == 0)
        return 0;
    return aura_hash_set_checked(hash_val, pair_val, aura_jit_owner_capability_tenant(),
                                 aura_jit_owner_sandbox_mode());
}
int64_t aura_hash_remove(int64_t hash_val, int64_t key_val) {
    // Issue #3720: Mutate choke before tombstone write (parity with hash-set!).
    // Issue #5190: same unpublished-local exemption as aura_hash_set.
    aura_hash_mutate_operand_push(hash_val);
    struct Pop {
        ~Pop() { aura_hash_mutate_operand_pop(); }
    } pop;
    if (aura_jit_owner_require_effect(aura::compiler::security::kEffectMutate, "hash-remove!") == 0)
        return 0;
    // Issue #157 Phase 2: write lock — writes the FlatHashTable
    // metadata (slot -> HASH_TOMBSTONE) and decrements size.
    aura_lock_workspace_write();
    int64_t result = 0; // not found
    const auto hidx = static_cast<std::size_t>(static_cast<uint64_t>(hash_val) >> 6u);
    const std::scoped_lock lock(aura_hash_registry_mutex(), aura_hash_shard_mutex(hidx));
    if (hidx < g_hash_tables.size() && g_hash_tables[hidx]) {
        // Issue #4093: same production-face tenant gate as aura_hash_set —
        // Mutate stays the choke; the owner compare skips the tombstone
        // write on a foreign / Strict-MT-unstamped table (deny via
        // check_workspace_isolation). Face probe precedes the stamp load.
        if (jit_tenant_gate_armed(aura_jit_owner_sandbox_mode())) {
            const std::uint64_t slot_tenant =
                (hidx < g_hash_tenants.size()) ? g_hash_tenants[hidx] : 0;
            if (jit_tenant_gate(slot_tenant, aura_jit_owner_capability_tenant(), "hash-remove!")) {
                aura_unlock_workspace_write();
                return result;
            }
        }
        auto* ht = g_hash_tables[hidx];
        auto meta = ht->metadata();
        auto keys = ht->keys();
        uint64_t cap = ht->capacity;
        uint64_t h = splitmix64_hash(key_val);
        for (uint64_t i = 0; i < cap; ++i) {
            uint64_t slot = probe_slot(h, i, cap);
            uint8_t m = meta[slot];
            if (m == HASH_EMPTY)
                break; // not found
            if (m == HASH_OCCUPIED && keys[slot] == key_val) {
                // Mark as tombstone. A subsequent insert can fill
                // this slot (reusing the deleted entry's probe
                // distance). If no insert follows, the slot stays
                // a tombstone until rebuild.
                if ((aura_gc_barrier_load() & kAuraGcBarrierSatb) != 0) {
                    aura_gc_satb_record_slow(keys[slot]);
                    aura_gc_satb_record_slow(ht->values()[slot]);
                }
                meta[slot] = HASH_TOMBSTONE;
                --ht->size;
                ++ht->tombstones();
                // Issue #6126: reclaim tombstones on bulk deletion so subsequent
                // missing-key lookups stay O(1) without growing capacity.
                const uint64_t used = ht->size + ht->tombstones();
                if (ht->tombstones() * 2 > ht->capacity || used * 10 > ht->capacity * 7) {
                    uint64_t new_cap =
                        (ht->size * 10 > ht->capacity * 7) ? (ht->capacity * 2) : ht->capacity;
                    if (new_cap < 8)
                        new_cap = 8;
                    if (auto* rebuilt = ht->rebuild(new_cap)) {
                        aura_retire_hash_table(ht);
                        g_hash_tables[hidx] = rebuilt;
                    }
                }
                result = 1;
                break;
            }
            // HASH_TOMBSTONE: keep probing
        }
    }
    aura_unlock_workspace_write();
    return result;
}
// Issue #4093: JIT hash alloc seam — the C-ABI alloc shape aura_alloc_pair
// has for pairs, in the #4036 explicit-tenant form (light-link binaries
// shadow the strong owner hook, so tests stamp the owning principal
// directly). Same g_hash_tables publish + g_hash_tenants stamp point as the
// evaluator hash prim; not a second capability model. Returns the raw
// hash_val (hidx << 6 — the same >>6 index space the JIT C ABI decodes; the
// C ABI consumers do not read the low tag bits the `hash` prim sets).
extern "C" int64_t aura_hash_alloc_tenant(int64_t owner_tenant) {
    auto* ht = FlatHashTable::create(::aura::scale::kBits32);
    if (!ht)
        return -1;
    aura_lock_workspace_write();
    const std::scoped_lock registry_lock(aura_hash_registry_mutex());
    const auto hidx = g_hash_tables.size();
    g_hash_tables.push_back(ht);
    if (g_hash_tenants.size() < g_hash_tables.size())
        g_hash_tenants.resize(g_hash_tables.size(), 0);
    g_hash_tenants[hidx] = static_cast<std::uint64_t>(owner_tenant);
    // Issue #5190: a JIT (hash) is a local table until something publishes it.
    aura_hash_mark_local(static_cast<std::uint64_t>(hidx));
    aura_unlock_workspace_write();
    return static_cast<int64_t>(static_cast<uint64_t>(hidx) << 6);
}
// ── Forward declarations (defined below, same extern "C" block) ──
int64_t aura_alloc_float(double value);
double aura_float_ref(int64_t val);
int64_t aura_alloc_string(const char* text);
const char* aura_string_ref(int64_t val);
// === Type coercion (CastOp) ===
// Coerces a tagged value to the expected type_tag.
// type_tag: 0=Int, 1=String, 2=Bool, 3=Dynamic/Any, 4=Float
// Must match the IR interpreter's CastOp cases exactly.
// Operates on EvalValue-compatible tagged values.
int64_t aura_cast_op(int64_t val, int64_t type_tag) {
    using aura::compiler::types::float_idx_raw_v2;
    using aura::compiler::types::is_float_raw_v2;
    using aura::compiler::types::is_string_raw_v2;
    auto is_bool = [](int64_t v) { return v == 3 || v == 7; };
    // Issue #181 Cycle 2: v2 string encoding. (v & 3) == 2 is
    // the dedicated string tag. Range check via STRING_BIAS_VAL_2
    // is the safety belt (catches fixnums in the right range
    // that happen to have the string tag bit set).
    auto is_string = [](int64_t v) { return is_string_raw_v2(v); };
    auto is_fixnum = [](int64_t v) { return (v & 1) == 0; }; // #4482
    // Issue #613: v2 float encoding — (v&3)==0 + range check.
    auto is_float = [](int64_t v) { return is_float_raw_v2(v); };
    // Issue #5933: the JIT passes line<<16|col in the high bits of the
    // tag operand. Tags 8..15 are the strict (checked, no conversion)
    // form of 0..7 used by typed parameter / annotation boundaries.
    const auto tag_bits = static_cast<std::uint64_t>(type_tag);
    const int64_t blame = static_cast<int64_t>(tag_bits >> 8);
    const int64_t raw_tag = static_cast<int64_t>(tag_bits & 0xFFu);
    const bool strict = raw_tag >= 8;
    const int64_t base_tag = strict ? raw_tag - 8 : raw_tag;
    auto fail = [&](int64_t tag) -> int64_t { return aura_cast_boundary_error(tag, blame, val); };
    // Issue #5933: a full numeric string, not a prefix. `atoll` accepted
    // "12abc" and a failed parse became 0; the checked boundary only
    // accepts what `string->number` would.
    auto parse_int = [&](std::string_view text, int64_t& out) -> bool {
        if (text.empty())
            return false;
        auto res = std::from_chars(text.data(), text.data() + text.size(), out);
        return res.ec == std::errc{} && res.ptr == text.data() + text.size();
    };
    auto parse_float = [&](std::string_view text, double& out) -> bool {
        if (text.empty())
            return false;
        auto res = std::from_chars(text.data(), text.data() + text.size(), out);
        return res.ec == std::errc{} && res.ptr == text.data() + text.size();
    };
    switch (base_tag) {
        case 0: { // Int
            if (is_fixnum(val))
                return val;
            if (strict)
                return fail(0);
            if (is_bool(val))
                return (val == 7) ? 2 : 0; // #t→1<<1=2, #f→0<<1=0
            if (is_string(val)) {
                auto* s = aura_string_ref(val);
                int64_t parsed = 0;
                if (s && parse_int(s, parsed))
                    return static_cast<int64_t>(static_cast<std::uint64_t>(parsed) << 1);
                return fail(0);
            }
            if (is_float(val)) {
                double d = aura_float_ref(val);
                // Issue #6305: guard NaN/Inf/out-of-fixnum-range before double->int64 cast.
                if (!std::isfinite(d) || d < -4611686018427387904.0 || d >= 4611686018427387904.0)
                    return fail(0);
                const auto iv = static_cast<int64_t>(d);
                return static_cast<int64_t>(static_cast<std::uint64_t>(iv) << 1);
            }
            return fail(0);
        }
        case 1: { // String
            if (is_string(val))
                return val;
            if (strict)
                return fail(1);
            std::string s;
            if (is_fixnum(val))
                s = std::to_string(val / 2);
            else if (is_bool(val))
                s = (val == 7) ? "#t" : "#f";
            else if (is_float(val)) {
                double d = aura_float_ref(val);
                s = std::to_string(d);
            } else
                return fail(1);
            return aura_alloc_string(s.c_str());
        }
        case 2: { // Bool
            if (is_bool(val))
                return val;
            if (strict)
                return fail(2);
            return (val == 3) ? 3 : 7; // #f=3, everything else #t=7
        }
        case 4: { // Float
            if (is_float(val))
                return val;
            if (strict)
                return fail(4);
            if (is_fixnum(val))
                return aura_alloc_float(static_cast<double>(val) / 2.0);
            if (is_string(val)) {
                auto* s = aura_string_ref(val);
                double parsed = 0.0;
                if (s && parse_float(s, parsed))
                    return aura_alloc_float(parsed);
                return fail(4);
            }
            if (is_bool(val))
                return aura_alloc_float((val == 7) ? 1.0 : 0.0);
            return fail(4);
        }
        default: // Dynamic / unknown: pass through
            return val;
    }
}
// === Reset runtime state (for session isolation) ===
// Forward declaration — definition is at the bottom of the file
// because it touches g_string_pool / g_float_pool (which are
// declared further down).
// Issue #170 Phase 1 / item #2: per-fiber exception stack
// for the JIT's try/catch handling. Mirrors the IR executor's
// ex_stack_ (ir_executor_impl.cpp:641-680).
//
// Issue #195: per-fiber exception state (replacing the
// thread_local storage). Each fiber gets its own
// std::vector<ExFrame>, keyed by a fiber id. The
// `g_current_fiber_id_fn` hook is installed by the
// CompilerService (via the fiber infrastructure in
// serve/fiber.cpp). Defaults to fiber id 0 (the implicit
// 'main' thread / single-threaded case) so callers that
// don't install a hook get the same behavior as the
// pre-#195 thread_local version.
//
// Layout per frame:
//   handler_block: the IR block id to branch to on raise
//   payload_slot:  the local slot where the cause should be stored
//
// The stack is LIFO. aura_exception_push appends, aura_exception_pop
// removes the top, aura_exception_top returns the top frame's
// fields without popping. Raises branch directly to handler_block
// (no longjmp) — the JIT's lower() for OpRaise reads the top
// frame via aura_exception_top and emits a Br to handler_block.
struct ExFrame {
    std::uint64_t handler_block;
    std::uint64_t payload_slot;
};
// Issue #195: per-fiber exception state. The map is keyed
// on fiber id (uint64_t). The default fiber id is 0 (when
// no hook is installed). Concurrent fibers on the same
// thread get isolated exception state.
//
// The g_fiber_ex_stacks_mtx_ protects concurrent access
// from multiple fibers / threads. The mutex is held only
// during map lookup + vector mutation (microseconds);
// it's NOT held during JIT execution or exception handling.
static std::unordered_map<std::uint64_t, std::vector<ExFrame>> g_fiber_ex_stacks;
static std::mutex g_fiber_ex_stacks_mtx_;
// Issue #195: hook to get the current fiber's id. Set by
// CompilerService via the fiber infrastructure. The hook
// is `extern "C"` so it can be called from JIT-compiled
// code (the LLVM personality function calls it to find
// the right per-fiber ExStack). When no hook is installed,
// defaults to fiber id 0 (single-threaded / single-fiber
// behavior).
// SSOT definition + setter/getter live in runtime_ssot.cpp
// (libaura_tl_arena.so) so libaura_test_objects.so resolves
// aura_set_current_fiber_id_fn at load time without the JIT SOs.
static aura_fiber_id_fn_t current_fiber_id_hook() noexcept {
    return aura_get_current_fiber_id_fn();
}
// Helper: get the current fiber's ExStack, creating an empty
// one if it doesn't exist yet. Holds the mutex briefly.
static std::vector<ExFrame>& get_current_ex_stack() {
    std::uint64_t fid = current_fiber_id_hook() ? current_fiber_id_hook()() : 0;
    std::scoped_lock lock(g_fiber_ex_stacks_mtx_);
    return g_fiber_ex_stacks[fid];
}
extern "C" void aura_exception_push(std::uint64_t handler_block, std::uint64_t payload_slot) {
    std::uint64_t fid = current_fiber_id_hook() ? current_fiber_id_hook()() : 0;
    std::scoped_lock lock(g_fiber_ex_stacks_mtx_);
    g_fiber_ex_stacks[fid].push_back({handler_block, payload_slot});
}
extern "C" void aura_exception_pop() {
    std::uint64_t fid = current_fiber_id_hook() ? current_fiber_id_hook()() : 0;
    std::scoped_lock lock(g_fiber_ex_stacks_mtx_);
    auto& s = g_fiber_ex_stacks[fid];
    if (!s.empty())
        s.pop_back();
}
extern "C" std::uint64_t aura_exception_top_handler() {
    std::uint64_t fid = current_fiber_id_hook() ? current_fiber_id_hook()() : 0;
    std::scoped_lock lock(g_fiber_ex_stacks_mtx_);
    auto it = g_fiber_ex_stacks.find(fid);
    if (it == g_fiber_ex_stacks.end() || it->second.empty())
        return 0;
    return it->second.back().handler_block;
}
extern "C" std::uint64_t aura_exception_top_payload() {
    std::uint64_t fid = current_fiber_id_hook() ? current_fiber_id_hook()() : 0;
    std::scoped_lock lock(g_fiber_ex_stacks_mtx_);
    auto it = g_fiber_ex_stacks.find(fid);
    if (it == g_fiber_ex_stacks.end() || it->second.empty())
        return ~0ULL;
    return it->second.back().payload_slot;
}
extern "C" std::uint64_t aura_exception_depth() {
    std::uint64_t fid = current_fiber_id_hook() ? current_fiber_id_hook()() : 0;
    std::scoped_lock lock(g_fiber_ex_stacks_mtx_);
    auto it = g_fiber_ex_stacks.find(fid);
    if (it == g_fiber_ex_stacks.end())
        return 0;
    return static_cast<std::uint64_t>(it->second.size());
}
// Issue #195: per-fiber observability. Returns the depth
// for a specific fiber id (not necessarily the current one).
// Used by the (jit:exception-fibers) Aura primitive to
// enumerate all fibers with active exception state.
extern "C" std::uint64_t aura_exception_depth_for_fiber(std::uint64_t fid) {
    std::scoped_lock lock(g_fiber_ex_stacks_mtx_);
    auto it = g_fiber_ex_stacks.find(fid);
    if (it == g_fiber_ex_stacks.end())
        return 0;
    return static_cast<std::uint64_t>(it->second.size());
}
// Issue #195: number of distinct fiber ids that have
// exception state. Used by the (jit:exception-fibers)
// Aura primitive.
extern "C" std::uint64_t aura_exception_fiber_count() {
    std::scoped_lock lock(g_fiber_ex_stacks_mtx_);
    return static_cast<std::uint64_t>(g_fiber_ex_stacks.size());
}
// Issue #195: clear all per-fiber exception state. Called
// by the session-reset path (was previously clearing the
// thread_local g_ex_stack).
extern "C" void aura_exception_clear_all() {
    std::scoped_lock lock(g_fiber_ex_stacks_mtx_);
    g_fiber_ex_stacks.clear();
}
// === Display bridge ===
void aura_display_int(int64_t val) {
    // Fixnum-only: value is already untagged (caller shifts) or raw fixnum bits.
    fprintf(stdout, "%ld", static_cast<long>(val));
    fflush(stdout);
}
void aura_display_char(char c) {
    fputc(c, stdout);
    fflush(stdout);
}
// Issue #2574: Scheme `write` external representation for a string.
// Wraps in quotes and escapes ", \, and common controls so the form is
// re-readable. display uses raw fputs (no escapes).
static void fputs_scheme_write_string(const char* s, FILE* out) {
    if (!s)
        s = "";
    fputc('"', out);
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(s); *p; ++p) {
        switch (*p) {
            case '"':
                fputs("\\\"", out);
                break;
            case '\\':
                fputs("\\\\", out);
                break;
            case '\n':
                fputs("\\n", out);
                break;
            case '\r':
                fputs("\\r", out);
                break;
            case '\t':
                fputs("\\t", out);
                break;
            default:
                if (*p < ::aura::scale::kMask20 || *p == 0x7f)
                    fprintf(out, "\\x%02X;", static_cast<unsigned>(*p));
                else
                    fputc(static_cast<int>(*p), out);
                break;
        }
    }
    fputc('"', out);
}
// Issue #5176: vector elements live on the evaluator that minted them.
// Unwired (AOT / light-link) leaves display on the raw-word fallback.
// Issue #6334: aura_jit_runtime.cpp is compiled into libaura_test_objects,
// libaura_jit_{light,}_test_objects and the production binary. Keep the
// hook state as inline variables so dynamic-linker interposition folds it
// to one process-wide instance instead of duplicate ASAN ODR globals.
struct JitVectorWalkHook {
    int (*fn)(void*, std::int64_t, void (*)(std::int64_t, void*), void*) = nullptr;
    void* user = nullptr;
};
inline std::mutex g_vector_walk_mtx;
inline JitVectorWalkHook g_vector_walk;
extern "C" void aura_set_jit_vector_walk(int (*fn)(void*, std::int64_t,
                                                   void (*)(std::int64_t, void*), void*),
                                         void* user) {
    std::scoped_lock lock(g_vector_walk_mtx);
    g_vector_walk = {fn, user};
}
extern "C" void aura_clear_jit_vector_walk_if_user(void* user) {
    std::scoped_lock lock(g_vector_walk_mtx);
    if (g_vector_walk.user == user)
        g_vector_walk = {};
}
static bool display_jit_vector(std::int64_t val, std::int64_t write_mode);
// Issue #2572: full tagged-value display for JIT PrimCall fast-path.
// Previous fast-path always called aura_display_int on the raw EvalValue
// bits, so string constants (v2 STRING_BIAS encoding) printed as huge
// negative integers (e.g. -8999999999999999998) — multi-(display …) in
// JIT-compiled / module-exported procedures garbling to "msgmsg" or
// number soup. Tree-walker / AURA_FORCE_IR used evaluator io_print_val.
// write_mode: 0 = display (raw string content), 1 = write (quoted+escaped).
// Issue #2574: write_mode=1 escapes embedded quotes/backslashes/controls.
// Issue #2575: ABI write_mode is int64_t (matches LLVM i64); PrimCall
// must re-intern evaluator strings into g_string_pool first.
void aura_display_value(int64_t val, int64_t write_mode) {
    using aura::compiler::types::is_fixnum;
    using aura::compiler::types::is_ref;
    using aura::compiler::types::is_string_raw_v2;
    using aura::compiler::types::kSpecialFalse;
    using aura::compiler::types::kSpecialTrue;
    using aura::compiler::types::kSpecialVoid;
    using aura::compiler::types::ref_index;
    using aura::compiler::types::ref_type;
    using aura::compiler::types::RefHash;
    using aura::compiler::types::RefPair;
    using aura::compiler::types::RefVector;
    // Nesting depth for pair cars. The cdr walk below stays in this frame,
    // so a long list does not count as nested.
    static thread_local int display_depth = 0;
    if (display_depth >= ::aura::scale::kBits64) {
        fputs("...", stdout);
        fflush(stdout);
        return;
    }
    struct DisplayDepth {
        explicit DisplayDepth(int& d)
            : d_(d) {
            ++d_;
        }
        ~DisplayDepth() { --d_; }
        int& d_;
    } depth_guard(display_depth);
    if (val == kSpecialVoid) {
        fputs("()", stdout);
        fflush(stdout);
        return;
    }
    if (val == aura::compiler::types::kSpecialUnspecified) { // #4502
        fputs("#<unspecified>", stdout);
        fflush(stdout);
        return;
    }
    if (val == kSpecialFalse) {
        fputs("#f", stdout);
        fflush(stdout);
        return;
    }
    if (val == kSpecialTrue) {
        fputs("#t", stdout);
        fflush(stdout);
        return;
    }
    // v2 string: (v & 3) == 2 and in STRING_BIAS range
    if (is_string_raw_v2(val)) {
        const char* s = aura_string_ref(val);
        if (!s)
            s = "";
        if (write_mode)
            fputs_scheme_write_string(s, stdout);
        else
            fputs(s, stdout);
        fflush(stdout);
        return;
    }
    // Fixnum: low bit clear, above float bias band (see classify_eval_value_tag)
    if (is_fixnum(val)) { // #4482
        fprintf(stdout, "%ld", static_cast<long>(val >> 1));
        fflush(stdout);
        return;
    }
    // Float v2 (if available)
    if (aura::compiler::types::is_float_raw_v2(val)) {
        // Issue #4468: same shortest spelling as the tree-walker printer.
        const auto s = aura::compiler::format_float_shortest(aura_float_ref(val));
        fputs(s.c_str(), stdout);
        fflush(stdout);
        return;
    }
    // Issue #4727: symbol atom (ImmKind 10). Print the interned name; the
    // raw word would be an unreadable 0x??.. . write mode is the same text
    // (R7RS write of a symbol is its bare name).
    if (aura::compiler::types::is_symbol_raw_v2(val)) {
        const auto sidx = static_cast<int64_t>(aura::compiler::types::symbol_idx_raw_v2(val));
        const char* s = aura_symbol_name(sidx);
        if (s && s[0] != '\0')
            fputs(s, stdout);
        else
            fprintf(stdout, "<symbol[%lld]>", static_cast<long long>(sidx));
        fflush(stdout);
        return;
    }
    // Issue #4321: keyword ref. Print the interned name (:find),
    // not the raw tagged bits.
    if (aura::compiler::types::is_ref(val) &&
        aura::compiler::types::ref_type(val) == aura::compiler::types::RefKeyword) {
        const auto kidx = aura::compiler::types::ref_index(val);
        const char* s = aura_keyword_name(static_cast<int64_t>(kidx));
        if (s && s[0] != '\0')
            fputs(s, stdout);
        else
            fprintf(stdout, ":%zu", static_cast<size_t>(kidx));
        fflush(stdout);
        return;
    }
    // Issue #4603: error values are named on stderr and mark the run
    // failed (#4497), like the evaluator display prim. `(car 5)` under
    // --jit used to print the raw RefError word (33).
    if (aura::compiler::types::is_ref(val) &&
        aura::compiler::types::ref_type(val) == aura::compiler::types::RefError) {
        void (*fn)(void*, std::int64_t) = nullptr;
        void* user = nullptr;
        {
            std::scoped_lock lock(g_error_display_mtx);
            fn = g_error_display.fn;
            user = g_error_display.user;
        }
        if (fn) {
            fflush(stdout);
            fn(user, val);
            return;
        }
    }
    // Issue #5175: JIT cons lives in g_pair_slots. The raw word (129 for
    // pair 2) is not the list. Print the chain the way the evaluator does.
    if (is_ref(val) && ref_type(val) == static_cast<std::uint64_t>(RefPair)) {
        fputc('(', stdout);
        bool first = true;
        int n = 0;
        while (is_ref(val) && ref_type(val) == static_cast<std::uint64_t>(RefPair) &&
               n < ::aura::scale::kTwoHundredFiftySix) {
            const auto id = ref_index(val);
            if (id >= g_pair_slots.size() || g_pair_slots[id] == nullptr) {
                val = kSpecialVoid;
                break;
            }
            if (!first)
                fputc(' ', stdout);
            first = false;
            const std::int64_t car = g_pair_slots[id]->car;
            const std::int64_t cdr = g_pair_slots[id]->cdr;
            aura_display_value(car, write_mode);
            val = cdr;
            ++n;
        }
        if (val != kSpecialVoid) {
            if (!first)
                fputs(" . ", stdout);
            aura_display_value(val, write_mode);
        }
        fputc(')', stdout);
        fflush(stdout);
        return;
    }
    // Issue #5176: a vector word (141 for slot 2) is not the value. Elements
    // are on the evaluator heap. A missing slot prints <vector>, like
    // io_print_val. write_mode quotes strings inside the vector.
    if (is_ref(val) && ref_type(val) == static_cast<std::uint64_t>(RefVector)) {
        if (display_jit_vector(val, write_mode))
            return;
    }
    // Issue #5176: occupancy, the same text as io_print_val (<hash[1]> for
    // one entry). The slot index is a different printer.
    if (is_ref(val) && ref_type(val) == static_cast<std::uint64_t>(RefHash)) {
        const auto id = ref_index(val);
        const std::scoped_lock lock(aura_hash_registry_mutex(), aura_hash_shard_mutex(id));
        std::size_t n = 0;
        if (id < g_hash_tables.size() && g_hash_tables[id])
            n = static_cast<std::size_t>(g_hash_tables[id]->size);
        fprintf(stdout, "<hash[%zu]>", n);
        fflush(stdout);
        return;
    }
    // Fallback: keep prior raw dump for unknown tags (debug visibility)
    fprintf(stdout, "%ld", static_cast<long>(val));
    fflush(stdout);
}
// Prints #(...) for a live vector slot, or <vector> when the slot is gone.
// Returns false only when no evaluator walk is wired.
static bool display_jit_vector(std::int64_t val, std::int64_t write_mode) {
    int (*fn)(void*, std::int64_t, void (*)(std::int64_t, void*), void*) = nullptr;
    void* user = nullptr;
    {
        std::scoped_lock lock(g_vector_walk_mtx);
        fn = g_vector_walk.fn;
        user = g_vector_walk.user;
    }
    if (!fn)
        return false;
    struct Ctx {
        std::int64_t write_mode;
        bool started = false;
    } ctx{write_mode};
    auto emit = [](std::int64_t elem, void* raw) {
        auto* c = static_cast<Ctx*>(raw);
        if (c->started)
            fputc(' ', stdout);
        else {
            fputs("#(", stdout);
            c->started = true;
        }
        aura_display_value(elem, c->write_mode);
    };
    const int found = fn(user, val, emit, &ctx);
    if (found > 0) {
        if (!ctx.started)
            fputs("#(", stdout);
        fputc(')', stdout);
        fflush(stdout);
        return true;
    }
    if (found == 0) {
        fputs("<vector>", stdout);
        fflush(stdout);
        return true;
    }
    return false;
}
void aura_newline() {
    fputc('\n', stdout);
    fflush(stdout);
}
// ── Float pool (shared between alloc and ref) ────
// Issue #613: v2 float encoding (mirrors v2 string encoding).
// The pre-#613 encoding (`-10^16 - idx`, no shift) interleaved
// `(v&3) == 2` and `(v&3) == 3` values with the v2 dispatch
// table (#571), causing the bash/integ regression: float values
// at idx % 4 == 2 misclassified as StringV2, idx % 4 == 3 as
// Special/Unknown, etc. Fix: shift `idx` left by 2 so the low
// 2 bits of every encoded float are 0 (same shape as fixnums —
// the v2 range check `v <= FLOAT_BIAS_VAL_2 && v > STRING_BIAS_VAL_2`
// disambiguates).
// Issue #1307 (P0): mutex — concurrent push_back + read was UB.
// Issue #6048: chunked atomically-published slots let readers load a boxed
// float without the pool mutex; per-owner free stacks make reuse O(1).
inline constexpr std::size_t kFloatChunkBits = 12;
inline constexpr std::size_t kFloatChunkSize = std::size_t{1} << kFloatChunkBits;
inline constexpr std::size_t kFloatChunkMask = kFloatChunkSize - 1;
inline constexpr std::size_t kFloatMaxChunks = 1u << 16;
struct FloatPoolChunk {
    std::array<std::atomic<double>, kFloatChunkSize> vals;
};
inline std::atomic<FloatPoolChunk*> g_float_chunks[kFloatMaxChunks]{};
inline std::atomic<std::size_t> g_float_pool_size{0};
inline std::atomic<std::uint64_t> g_float_box_total{0};
inline std::atomic<std::uint64_t> g_float_pool_capacity_exhausted{0};
inline constexpr std::size_t kFloatPoolMaxSlots = kFloatMaxChunks << kFloatChunkBits;
inline std::size_t float_pool_capacity_limit() noexcept {
    const auto configured = ::aura::config::size(::aura::config::Key::AURA_FLOAT_POOL_MAX_SLOTS);
    if (configured == 0 || configured > kFloatPoolMaxSlots)
        return kFloatPoolMaxSlots;
    return configured;
}
extern "C" std::uint64_t aura_float_pool_capacity_exhausted_total() noexcept {
    return g_float_pool_capacity_exhausted.load(std::memory_order_relaxed);
}
extern "C" std::uint64_t aura_jit_float_box_count() {
    return g_float_box_total.load(std::memory_order_relaxed);
}
static std::mutex g_float_pool_mtx;
// The float-pool face of the string/hash slot reclaim. A boxed float is an
// index into this process-global pool; before this, every general-path float
// op pushed a slot that was never reclaimed (only aura_reset_runtime cleared
// it), so a long run's RSS grew linearly with total float ops. The reclaim
// (file-mode / tree-walker) now marks the slots live values reference and
// hands the dead ones back here, exactly as release_unreachable_string_slots
// does for the evaluator string heap.
//   g_float_tenants     — owning principal per slot (capability_tenant_id_ of
//                         the Evaluator that minted it). Only a slot THIS
//                         evaluator owns is released by its reclaim, so a
//                         second serve session never loses a box it holds.
//   g_float_on_freelist / g_float_free_list — released slots awaiting reuse.
//   g_float_mint_serial — monotonic mint stamp; a slot minted after the mark
//                         collected its roots is newborn and not judged.
// These side tables are `inline` so every DSO that links this TU (the aura
// binary, libaura_test_objects.so, libaura_jit_light_test_objects.so, the JIT
// SO) shares ONE instance. aura_jit_runtime.cpp is compiled into several of
// them; a plain anonymous-namespace definition gave each DSO its own copy,
// and the dynamic linker resolved the pool's accessors to one copy while the
// reclaim's pushes went to another — the free list then grew a buffer the
// allocator consolidated against the primitive registry's bucket array
// (corrupted size vs. prev_size, #5389). inline variables fold to a single
// definition across the whole process, matching g_float_pool's SSOT intent.
inline std::vector<std::uint64_t> g_float_tenants;
inline std::vector<std::uint8_t> g_float_on_freelist;
inline std::unordered_map<std::uint64_t, std::vector<std::size_t>> g_float_free_by_owner;
inline std::size_t g_float_free_count = 0;
inline std::vector<std::uint64_t> g_float_mint_serial;
inline std::uint64_t g_float_mint_serial_next = 0;
inline void float_resize_side_tables(std::size_t needed) {
    if (g_float_tenants.size() < needed)
        g_float_tenants.resize(needed, 0);
    if (g_float_on_freelist.size() < needed)
        g_float_on_freelist.resize(needed, 0);
    if (g_float_mint_serial.size() < needed)
        g_float_mint_serial.resize(needed, 0);
}
inline FloatPoolChunk* float_chunk_for_write(std::size_t idx) {
    const std::size_t chunk_index = idx >> kFloatChunkBits;
    if (chunk_index >= kFloatMaxChunks)
        return nullptr;
    auto* chunk = g_float_chunks[chunk_index].load(std::memory_order_relaxed);
    if (chunk == nullptr) {
        chunk = new FloatPoolChunk();
        g_float_chunks[chunk_index].store(chunk, std::memory_order_release);
    }
    return chunk;
}
inline bool float_store(std::size_t idx, double value) {
    auto* chunk = float_chunk_for_write(idx);
    if (chunk == nullptr)
        return false;
    chunk->vals[idx & kFloatChunkMask].store(value, std::memory_order_relaxed);
    return true;
}
inline double float_load(std::size_t idx) noexcept {
    const std::size_t chunk_index = idx >> kFloatChunkBits;
    if (chunk_index >= kFloatMaxChunks)
        return 0.0;
    auto* chunk = g_float_chunks[chunk_index].load(std::memory_order_acquire);
    if (chunk == nullptr)
        return 0.0;
    return chunk->vals[idx & kFloatChunkMask].load(std::memory_order_relaxed);
}
// Owner / mint hooks declared in runtime_shared.h (strong defs in service.ixx,
// weak stubs in aura_jit_prim_dispatch_stub.cpp / test_concurrent_stubs.cpp).
std::int64_t aura_alloc_float(double value) {
    g_float_box_total.fetch_add(1, std::memory_order_relaxed);
    std::uint64_t bits = 0;
    std::memcpy(&bits, &value, sizeof bits);
    if (const auto inline_v = aura_abi_try_inline_float(bits); inline_v != 0)
        return static_cast<std::int64_t>(inline_v);
    std::size_t idx = 0;
    {
        std::scoped_lock lock(g_float_pool_mtx);
        const std::uint64_t owner = aura_jit_float_owner_tenant();
        auto& bucket = g_float_free_by_owner[owner];
        if (!bucket.empty()) {
            idx = bucket.back();
            bucket.pop_back();
            if (g_float_free_count > 0)
                --g_float_free_count;
        } else {
            idx = g_float_pool_size.load(std::memory_order_relaxed);
        }
        if (idx >= float_pool_capacity_limit() || !float_store(idx, value)) {
            // Issue #6133: never alias slot 0 on pool exhaustion; report an
            // explicit error value and count the event.
            g_float_pool_capacity_exhausted.fetch_add(1, std::memory_order_relaxed);
            idx = ~std::size_t{0};
        } else {
            float_resize_side_tables(idx + 1);
            if (idx >= g_float_pool_size.load(std::memory_order_relaxed))
                g_float_pool_size.store(idx + 1, std::memory_order_release);
            g_float_tenants[idx] = owner;
            g_float_on_freelist[idx] = 0;
            g_float_mint_serial[idx] = ++g_float_mint_serial_next;
        }
    }
    if (idx == ~std::size_t{0})
        return aura::compiler::types::make_ref(aura::compiler::types::RefError, 0);
    // Charge the reclaim window outside the pool lock: the hook takes the
    // owner Evaluator's own locks, and the pool lock is leaf-level.
    aura_jit_note_float_mint();
    return aura::compiler::types::make_float_raw_v2(static_cast<std::uint64_t>(idx));
}
// Issue #5856: n boxes in one pool lock (aura_ext make_rows_typed). Takes
// this owner's freed slots first (one pass over the free list from the back,
// the order aura_alloc_float reuses them in), then fresh slots. The caller
// charges the reclaim window once for all n.
void aura_alloc_floats(const double* values, std::size_t n, std::int64_t* out) {
    if (n == 0)
        return;
    g_float_box_total.fetch_add(n, std::memory_order_relaxed);
    std::vector<std::size_t> pooled_pos;
    pooled_pos.reserve(n);
    for (std::size_t pos = 0; pos < n; ++pos) {
        std::uint64_t bits = 0;
        std::memcpy(&bits, &values[pos], sizeof bits);
        if (const auto inline_v = aura_abi_try_inline_float(bits); inline_v != 0)
            out[pos] = static_cast<std::int64_t>(inline_v);
        else
            pooled_pos.push_back(pos);
    }
    if (pooled_pos.empty())
        return;
    std::scoped_lock lock(g_float_pool_mtx);
    const std::uint64_t owner = aura_jit_float_owner_tenant();
    auto& bucket = g_float_free_by_owner[owner];
    for (const std::size_t pos : pooled_pos) {
        std::size_t idx = 0;
        if (!bucket.empty()) {
            idx = bucket.back();
            bucket.pop_back();
            if (g_float_free_count > 0)
                --g_float_free_count;
        } else {
            idx = g_float_pool_size.load(std::memory_order_relaxed);
        }
        if (idx >= float_pool_capacity_limit() || !float_store(idx, values[pos])) {
            g_float_pool_capacity_exhausted.fetch_add(1, std::memory_order_relaxed);
            out[pos] = aura::compiler::types::make_ref(aura::compiler::types::RefError, 0);
            continue;
        }
        float_resize_side_tables(idx + 1);
        if (idx >= g_float_pool_size.load(std::memory_order_relaxed))
            g_float_pool_size.store(idx + 1, std::memory_order_release);
        g_float_tenants[idx] = owner;
        g_float_on_freelist[idx] = 0;
        g_float_mint_serial[idx] = ++g_float_mint_serial_next;
        out[pos] = aura::compiler::types::make_float_raw_v2(static_cast<std::uint64_t>(idx));
    }
}
double aura_float_ref(std::int64_t val) {
    if (!aura::compiler::types::is_float_raw_v2(val))
        return 0.0;
    if (!AURA_IS_POOLED_FLOAT(val)) {
        const std::uint64_t bits = aura::compiler::types::inline_float_bits_raw_v2(val);
        double d = 0.0;
        std::memcpy(&d, &bits, sizeof d);
        return d;
    }
    const std::uint64_t idx = aura::compiler::types::float_idx_raw_v2(val);
    const auto pool_count = g_float_pool_size.load(std::memory_order_acquire);
    if (idx < pool_count)
        return float_load(static_cast<std::size_t>(idx));
    return 0.0;
}
// Issue #4570: JIT float-pool size (the high-water mark) so
// `aura --jit-session` ";;floatpool" and the L1 test can assert that a
// float accumulator loop does not box per iteration.
extern "C" std::uint64_t aura_jit_float_pool_size() {
    return static_cast<std::uint64_t>(g_float_pool_size.load(std::memory_order_acquire));
}
// Mark-time snapshot of the free slots (1 = on the free list at the mark).
// release_unmarked uses it to tell "already free" from "free and re-minted
// since the mark" — the string heap's free_slot_snapshot, same contract.
extern "C" void aura_float_pool_free_snapshot(std::vector<std::uint8_t>& out) {
    std::scoped_lock lock(g_float_pool_mtx);
    out = g_float_on_freelist;
}
// The pool high-water at the mark; slots at or past it are newborn.
extern "C" std::uint64_t aura_float_pool_high_water() {
    return static_cast<std::uint64_t>(g_float_pool_size.load(std::memory_order_acquire));
}
// The mint serial limit: slots minted after this are newborn (the mark could
// not see their owning value yet). Read BEFORE collecting roots, same as the
// hash mint serial handshake.
extern "C" std::uint64_t aura_float_pool_mint_limit() {
    std::scoped_lock lock(g_float_pool_mtx);
    return g_float_mint_serial_next;
}
// Release the slots the reclaim found unreachable: seen[i] != 0 means slot i
// is still referenced. Only slots THIS owner minted are released (a second
// serve session's boxes are left alone). Slots already free, re-minted since
// the mark, or newborn are skipped. Returns the live slot count (high-water
// minus the free list) for the reclaim trigger basis.
extern "C" std::uint64_t
aura_float_pool_release_unmarked(const aura::compiler::GcMarkArray& seen,
                                 const std::vector<std::uint8_t>& free_at_mark,
                                 AuraPoolSweepWindow window) {
    std::scoped_lock lock(g_float_pool_mtx);
    const std::size_t limit =
        std::min(seen.size(), g_float_pool_size.load(std::memory_order_relaxed));
    for (std::size_t i = 0; i < limit; ++i) {
        if (seen.is_live(i))
            continue; // still referenced
        if (i < g_float_tenants.size() && g_float_tenants[i] != window.owner_tenant)
            continue; // not this evaluator's box
        if (i < free_at_mark.size() && free_at_mark[i])
            continue; // already free (or re-minted since the mark)
        if (i < g_float_on_freelist.size() && g_float_on_freelist[i])
            continue; // already on the free list
        if (i < g_float_mint_serial.size() && g_float_mint_serial[i] > window.mint_limit)
            continue; // newborn: minted after the mark collected its roots
        if (i < g_float_on_freelist.size())
            g_float_on_freelist[i] = 1;
        g_float_free_by_owner[window.owner_tenant].push_back(i);
        ++g_float_free_count;
    }
    const std::size_t total = g_float_pool_size.load(std::memory_order_relaxed);
    const std::size_t live = total > g_float_free_count ? total - g_float_free_count : 0;
    return static_cast<std::uint64_t>(live);
}
// Issue #5715: bounded-range float pool sweep for incremental GC slices.
extern "C" std::uint64_t
aura_float_pool_release_unmarked_range(const aura::compiler::GcMarkArray& seen,
                                       const std::vector<std::uint8_t>& free_at_mark,
                                       AuraPoolSweepWindow window, std::uint64_t* out_freed) {
    std::scoped_lock lock(g_float_pool_mtx);
    const std::size_t n =
        std::min({window.end_idx, seen.size(), g_float_pool_size.load(std::memory_order_relaxed)});
    std::uint64_t freed = 0;
    for (std::size_t i = window.begin_idx; i < n; ++i) {
        if (seen.is_live(i))
            continue;
        if (i < g_float_tenants.size() && g_float_tenants[i] != window.owner_tenant)
            continue;
        if (i < free_at_mark.size() && free_at_mark[i])
            continue;
        if (i < g_float_on_freelist.size() && g_float_on_freelist[i])
            continue;
        if (i < g_float_mint_serial.size() && g_float_mint_serial[i] > window.mint_limit)
            continue;
        if (i < g_float_on_freelist.size())
            g_float_on_freelist[i] = 1;
        g_float_free_by_owner[window.owner_tenant].push_back(i);
        ++g_float_free_count;
        ++freed;
    }
    if (out_freed != nullptr)
        *out_freed = freed;
    const std::size_t total = g_float_pool_size.load(std::memory_order_relaxed);
    const std::size_t live = total > g_float_free_count ? total - g_float_free_count : 0;
    return static_cast<std::uint64_t>(live);
}
// ── String pool ────────────────────────────────────────────
// Uses EvalValue-compatible encoding: STRING_BIAS_VAL - idx
// Issue #1306 (P0): mutex — concurrent push_back + index read was UB.
// Issue #2577: content intern map so repeated aura_alloc_string of the
// same text (PrimCall re-intern of identical results) reuses one slot.
namespace {
    constexpr std::size_t kStrInternShards = 64;
    constexpr std::size_t kStrInternMaxBytes = 128;
    struct alignas(::aura::scale::kBits64) StringInternShard {
        std::mutex mtx;
        std::unordered_map<std::string, std::size_t, aura::core::TransparentStringHash,
                           std::equal_to<>>
            map;
    };
    struct ShardedStringIntern {
        std::array<StringInternShard, kStrInternShards> shards;
        StringInternShard& shard(std::size_t idx) { return shards.at(idx); }
        void clear() {
            for (auto& entry : shards) {
                std::scoped_lock slock(entry.mtx);
                entry.map.clear();
            }
        }
    };
} // namespace
// Issue #6129: aura_jit_runtime.cpp is compiled into both libaura_test_objects
// and the light/full JIT DSOs. An anonymous-namespace table gave each DSO a
// destructor for the same interposed symbol (double free at exit, the #5389
// class); an inline variable folds to one instance across the process.
inline ShardedStringIntern g_string_intern;
inline std::atomic<std::uint64_t> g_string_pool_capacity_exhausted{0};
inline constexpr std::size_t kStringPoolMaxSlots = kStrMaxChunks << kStrChunkBits;
inline std::size_t jit_string_pool_capacity_limit() noexcept {
    const auto configured =
        ::aura::config::size(::aura::config::Key::AURA_JIT_STRING_POOL_MAX_SLOTS);
    if (configured == 0 || configured > kStringPoolMaxSlots)
        return kStringPoolMaxSlots;
    return configured;
}
extern "C" std::uint64_t aura_jit_string_pool_capacity_exhausted_total() noexcept {
    return g_string_pool_capacity_exhausted.load(std::memory_order_relaxed);
}
static std::mutex g_string_pool_mtx;
// Issue #6013 / #6215: called at the JIT Jump / self-call safepoint (all
// tagged JIT slots are mirrored in the frame roots there). Advance one
// bounded incremental slice every 4096 string allocations; a full STW mark
// here ran inside tier native calls and blew the incremental pause budget.
// Never collect from inside aura_alloc_string, where a live JIT temporary
// may not yet be in a slot.
extern "C" void aura_jit_string_gc_poll() noexcept {
    const std::uint64_t cur = g_string_alloc_since_gc.load(std::memory_order_relaxed);
    std::uint64_t next = g_string_gc_next.load(std::memory_order_relaxed);
    while (cur >= next) {
        if (g_string_gc_next.compare_exchange_weak(next, cur + kStringGcStride,
                                                   std::memory_order_relaxed)) {
            // JIT strings are swept at full-cycle completion only; request a
            // full incremental cycle so a minor streak cannot retain them.
            aura_gc_note_pending_reclaim();
            aura_maybe_collect_pairs_incremental();
            const std::uint64_t after = g_string_alloc_since_gc.load(std::memory_order_relaxed);
            const std::uint64_t stride =
                aura_gc_scheduler_work_pending() ? kStringGcActiveStride : kStringGcStride;
            g_string_gc_next.store(after + stride, std::memory_order_relaxed);
            break;
        }
    }
}
// Issue #5995 / #6064 / #6165: length-aware lock-free paged pool read.
// Chunks never move or reallocate, so returning the live slot's NUL-terminated
// buffer directly is zero-copy and safe for multiple simultaneous views.
extern "C" const char* aura_jit_pool_string_len(std::size_t idx, std::size_t* out_len) {
    if (idx < g_string_pool_size.load(std::memory_order_acquire)) {
        if (const auto* slot = jit_string_slot_ptr(idx)) {
            if (out_len != nullptr)
                *out_len = slot->text.size();
            return slot->text.c_str();
        }
    }
    if (out_len != nullptr)
        *out_len = 0;
    return nullptr;
}
// Access string by index from JIT pool (TLS copy so pointer stays valid
// until next call on this thread — safe vs concurrent alloc).
const char* aura_jit_pool_string(std::size_t idx) {
    return aura_jit_pool_string_len(idx, nullptr);
}
// Get JIT pool size (lock-free acquire load)
std::size_t aura_jit_pool_size() {
    return g_string_pool_size.load(std::memory_order_acquire);
}
namespace {
    // Issue #6064: per-worker free-slot TLAB (batch of 32 slots). Unclaimed
    // slots keep on_freelist == 1 so GC sweep skips them; reset bumps
    // g_string_pool_reset_epoch so stale TLABs self-invalidate in O(1).
    class StringSlotTlab {
    public:
        static constexpr std::size_t kBatch = 32;
        StringSlotTlab() = default;
        StringSlotTlab(const StringSlotTlab&) = delete;
        StringSlotTlab& operator=(const StringSlotTlab&) = delete;
        StringSlotTlab(StringSlotTlab&&) = delete;
        StringSlotTlab& operator=(StringSlotTlab&&) = delete;
        ~StringSlotTlab() {
            if (count_ == 0)
                return;
            if (epoch_ != g_string_pool_reset_epoch.load(std::memory_order_acquire))
                return;
            std::scoped_lock lock(g_string_pool_mtx);
            if (epoch_ != g_string_pool_reset_epoch.load(std::memory_order_relaxed))
                return;
            for (std::size_t pos = 0; pos < count_; ++pos)
                g_string_free_list.push_back(slots_.at(pos));
            count_ = 0;
        }
        std::size_t pop() {
            const std::uint64_t cur_epoch =
                g_string_pool_reset_epoch.load(std::memory_order_acquire);
            if (epoch_ != cur_epoch) {
                count_ = 0;
                epoch_ = cur_epoch;
            }
            if (count_ == 0) {
                std::scoped_lock lock(g_string_pool_mtx);
                epoch_ = g_string_pool_reset_epoch.load(std::memory_order_relaxed);
                const std::size_t cur_size = g_string_pool_size.load(std::memory_order_relaxed);
                while (count_ < kBatch && !g_string_free_list.empty()) {
                    const std::size_t freed_idx = g_string_free_list.back();
                    g_string_free_list.pop_back();
                    if (freed_idx < cur_size) {
                        slots_.at(count_++) = freed_idx;
                    }
                }
                const std::size_t need = kBatch - count_;
                if (need > 0) {
                    const std::size_t limit = jit_string_pool_capacity_limit();
                    const std::size_t room = cur_size < limit ? limit - cur_size : 0;
                    const std::size_t add = std::min(need, room);
                    const std::size_t base = cur_size;
                    const std::size_t new_size = base + add;
                    for (std::size_t idx = base; idx < new_size; ++idx) {
                        jit_string_ensure_chunk_locked(idx);
                        if (auto* slot = jit_string_slot_ptr(idx)) {
                            slot->on_freelist.store(1, std::memory_order_relaxed);
                        }
                        slots_.at(count_++) = idx;
                    }
                    if (add > 0)
                        g_string_pool_size.store(new_size, std::memory_order_release);
                }
            }
            if (count_ == 0)
                return ~std::size_t{0};
            return slots_.at(--count_);
        }

    private:
        std::uint64_t epoch_ = 0;
        std::array<std::size_t, kBatch> slots_{};
        std::size_t count_ = 0;
    };
    std::size_t pop_string_slot_tlab() {
        static thread_local StringSlotTlab tlab;
        return tlab.pop();
    }
    std::int64_t alloc_pool_string_view(std::string_view sv) {
        using aura::compiler::types::make_string_raw_v2;
        // Issue #6013: the GC poll runs at the JIT Jump safepoint, not here.
        g_string_alloc_since_gc.fetch_add(1, std::memory_order_relaxed);
        // Issue #6064: short strings (<= 128B) use 64-sharded content intern
        // (preserving #2577 without a global lock or shared_mutex); longer
        // non-symbol temporary strings bypass interning and pop directly from
        // the per-worker TLAB (zero locks on 31/32 allocations).
        const bool do_intern = sv.size() <= kStrInternMaxBytes;
        const std::size_t shard_idx =
            do_intern ? (aura::core::TransparentStringHash{}(sv) & (kStrInternShards - 1)) : 0;
        if (do_intern) {
            auto& shard = g_string_intern.shard(shard_idx);
            std::scoped_lock slock(shard.mtx);
            if (auto intern_it = shard.map.find(sv); intern_it != shard.map.end()) {
                const std::size_t hit = intern_it->second;
                if (hit < g_string_pool_size.load(std::memory_order_acquire)) {
                    if (auto* slot = jit_string_slot_ptr(hit);
                        slot != nullptr && slot->on_freelist.load(std::memory_order_acquire) == 0 &&
                        slot->text == sv) {
                        // Issue #6064: bump mint_serial under shard.mtx so a concurrent
                        // sweep re-checking mint_serial under shard.mtx never frees a
                        // slot revived from the intern table.
                        slot->mint_serial.store(
                            g_string_mint_serial_next.fetch_add(1, std::memory_order_relaxed) + 1,
                            std::memory_order_release);
                        return make_string_raw_v2(static_cast<std::uint64_t>(hit));
                    }
                }
                shard.map.erase(intern_it);
            }
        }
        const std::size_t idx = pop_string_slot_tlab();
        if (idx == ~std::size_t{0}) {
            g_string_pool_capacity_exhausted.fetch_add(1, std::memory_order_relaxed);
            return aura::compiler::types::make_ref(aura::compiler::types::RefError, 0);
        }
        if (auto* slot = jit_string_slot_ptr(idx)) {
            slot->text.assign(sv.data(), sv.size());
            slot->mint_serial.store(
                g_string_mint_serial_next.fetch_add(1, std::memory_order_relaxed) + 1,
                std::memory_order_release);
            slot->on_freelist.store(0, std::memory_order_release);
        }
        if (do_intern) {
            auto& shard = g_string_intern.shard(shard_idx);
            std::scoped_lock slock(shard.mtx);
            shard.map.try_emplace(std::string(sv), idx);
        }
        // Issue #181 Cycle 2: v2 string encoding.
        return make_string_raw_v2(static_cast<std::uint64_t>(idx));
    }
} // namespace
extern "C" std::int64_t aura_alloc_string_len(const char* bytes, std::size_t len) {
    if (bytes == nullptr)
        return alloc_pool_string_view(std::string_view{});
    return alloc_pool_string_view(std::string_view(bytes, len));
}
extern "C" std::int64_t aura_alloc_string(const char* text) {
    if (text == nullptr)
        return alloc_pool_string_view(std::string_view{});
    return alloc_pool_string_view(std::string_view(text));
}
const char* aura_string_ref(std::int64_t val) {
    using aura::compiler::types::string_idx_raw_v2;
    if (!aura::compiler::types::is_string_raw_v2(val))
        return "";
    const auto idx = static_cast<std::size_t>(string_idx_raw_v2(val));
    // Issue #1306 / #6064: TLS copy from lock-free paged slot.
    static thread_local std::string tls_ref;
    if (idx < g_string_pool_size.load(std::memory_order_acquire)) {
        if (const auto* slot = jit_string_slot_ptr(idx)) {
            tls_ref = slot->text;
            return tls_ref.c_str();
        }
    }
    return "";
}
// Copy a JIT-allocated string into an external string heap.
// Returns the new string index in the external heap, or -1 if not found.
// callback(idx) should return the new index after pushing to the external heap.
//
const char* aura_jit_string_content(std::int64_t val) {
    using aura::compiler::types::string_idx_raw_v2;
    if (!aura::compiler::types::is_string_raw_v2(val))
        return nullptr;
    const auto idx = static_cast<std::size_t>(string_idx_raw_v2(val));
    static thread_local std::string tls_content;
    if (idx < g_string_pool_size.load(std::memory_order_acquire)) {
        if (const auto* slot = jit_string_slot_ptr(idx)) {
            tls_content = slot->text;
            return tls_content.c_str();
        }
    }
    return nullptr;
}
// ── Arena push/pop wrappers (no pointer arg needed for JIT) ──
extern "C" void aura_jit_ev_req_arena_push() __attribute__((weak));
extern "C" int64_t aura_jit_ev_req_arena_pop(int64_t raw_res) __attribute__((weak));
void aura_arena_push() {
    tl_arena_push(&g_tl_arena);
}
void aura_arena_pop() {
    tl_arena_pop(&g_tl_arena);
}
extern "C" void aura_request_arena_push() {
    if (aura_jit_ev_req_arena_push != nullptr)
        aura_jit_ev_req_arena_push();
}
extern "C" int64_t aura_request_arena_pop(int64_t raw_res) {
    // Issue #5714: OpMakeClosure in LLVM JIT returns an untagged closure table
    // index (0..N-1), while tagged RefClosure values carry kTagClosure. Walk
    // the JIT closure's captured env cells before popping the Evaluator arena
    // so captured pairs/strings/vectors/hashes are promoted cleanly.
    if (aura_jit_ev_req_arena_promote_val != nullptr) {
        auto promote_jit_cid = [](std::size_t cid) {
            std::shared_lock<std::shared_mutex> rlock(g_closure_table_mtx);
            const auto span = closure_env_cells_for_densify_(cid);
            std::vector<int64_t> cells;
            cells.reserve(span.n);
            for (std::size_t i = 0; i < span.n; ++i)
                cells.push_back(span.data[i]);
            rlock.unlock();
            for (int64_t ev : cells) {
                aura_jit_ev_req_arena_promote_val(ev, "return");
                if (ev >= 0 && static_cast<std::size_t>(ev) < g_cell_heap.size()) {
                    const int64_t cv = g_cell_heap[static_cast<std::size_t>(ev)];
                    aura_jit_ev_req_arena_promote_val(cv, "return");
                }
            }
        };
        if (raw_res >= 0 && static_cast<std::size_t>(raw_res) < g_closure_envs.size()) {
            promote_jit_cid(static_cast<std::size_t>(raw_res));
        } else if (aura::compiler::types::is_ref(raw_res) &&
                   aura::compiler::types::ref_type(raw_res) == aura::compiler::types::RefClosure) {
            const auto cid = aura::compiler::types::ref_index(raw_res);
            if (aura::compiler::types::is_jit_closure_id(cid))
                promote_jit_cid(
                    static_cast<std::size_t>(aura::compiler::types::jit_closure_id_index(cid)));
            else if (!aura::compiler::types::is_ffi_closure_id(cid))
                promote_jit_cid(static_cast<std::size_t>(cid));
        }
    }
    int64_t out = raw_res;
    if (aura_jit_ev_req_arena_pop != nullptr)
        out = aura_jit_ev_req_arena_pop(raw_res);
    return out;
}
int64_t aura_arena_offset() {
    return static_cast<int64_t>(g_tl_arena.offset);
}
// ── Single-call hash table info (Phase 4b) ────────────────
// Returns all hash table data in one call. LLVM IR does 1 call, then GEP from the pointers.
// String key comparison callback (set by service.ixx).
// Both keys are EvalValue-encoded strings from different heaps.
// NULL = no string comparison needed (fixnum-only mode).
static int64_t (*g_hash_str_eq_fn)(int64_t, int64_t) = nullptr;
extern "C" void aura_set_hash_str_eq_callback(int64_t (*fn)(int64_t, int64_t)) {
    // Issue #1312 (P0): synchronize callback pointer with hash_key_eq readers.
    aura_lock_workspace_write();
    g_hash_str_eq_fn = fn;
    aura_unlock_workspace_write();
}
// Issue #4318: plant a pool slot without touching the intern map.
// Tests use it to put the same bytes at a second index. aura_alloc_string
// still returns the first interned index for that text.
extern "C" void aura_test_set_string_pool_slot(std::size_t idx, const char* s) {
    std::scoped_lock lock(g_string_pool_mtx);
    const std::size_t cur_size = g_string_pool_size.load(std::memory_order_relaxed);
    if (cur_size <= idx) {
        for (std::size_t fill_idx = cur_size; fill_idx <= idx; ++fill_idx) {
            jit_string_ensure_chunk_locked(fill_idx);
            if (auto* slot_ptr = jit_string_slot_ptr(fill_idx)) {
                slot_ptr->on_freelist.store(0, std::memory_order_relaxed);
            }
        }
        g_string_pool_size.store(idx + 1, std::memory_order_release);
    } else {
        jit_string_ensure_chunk_locked(idx);
    }
    if (auto* slot = jit_string_slot_ptr(idx)) {
        slot->text = s ? s : "";
        slot->mint_serial.store(g_string_mint_serial_next.fetch_add(1, std::memory_order_relaxed) +
                                    1,
                                std::memory_order_release);
        slot->on_freelist.store(0, std::memory_order_release);
    }
}
// Issue #6013 / #6064: JIT string pool mark snapshot + bounded sweep.
extern "C" void aura_jit_string_pool_free_snapshot(std::vector<std::uint8_t>& out) {
    const std::size_t pool_len = g_string_pool_size.load(std::memory_order_acquire);
    out.assign(pool_len, 1);
    for (std::size_t idx = 0; idx < pool_len; ++idx) {
        if (const auto* slot = jit_string_slot_ptr(idx)) {
            out[idx] = slot->on_freelist.load(std::memory_order_acquire);
        }
    }
}
extern "C" std::uint64_t aura_jit_string_pool_mint_limit() {
    return g_string_mint_serial_next.load(std::memory_order_acquire);
}
extern "C" void aura_jit_string_pool_touch(std::int64_t val) noexcept {
    if (!aura::compiler::types::is_string_raw_v2(val))
        return;
    const auto idx = static_cast<std::size_t>(aura::compiler::types::string_idx_raw_v2(val));
    if (idx >= g_string_pool_size.load(std::memory_order_acquire))
        return;
    if (auto* slot = jit_string_slot_ptr(idx);
        slot != nullptr && slot->on_freelist.load(std::memory_order_acquire) == 0) {
        slot->mint_serial.store(g_string_mint_serial_next.fetch_add(1, std::memory_order_relaxed) +
                                    1,
                                std::memory_order_release);
    }
}
extern "C" std::uint64_t
aura_jit_string_pool_release_unmarked_range(const aura::compiler::GcMarkArray& seen,
                                            const std::vector<std::uint8_t>& free_at_mark,
                                            AuraPoolSweepWindow window, std::uint64_t* out_freed) {
    // Issue #6140: the JIT epilogue publishes the return value into the
    // per-context return root handle before popping its root frame; no
    // cycle grace is needed. Sweep up to this cycle's mint limit directly.
    const std::uint64_t sweep_limit = window.mint_limit;
    if (sweep_limit == 0) {
        if (out_freed != nullptr)
            *out_freed = 0;
        return 0;
    }
    const std::size_t cur_size = g_string_pool_size.load(std::memory_order_acquire);
    const std::size_t n = std::min({window.end_idx, seen.size(), cur_size});
    std::vector<std::size_t> newly_freed;
    for (std::size_t i = window.begin_idx; i < n; ++i) {
        if (seen.is_live(i))
            continue;
        if (i < free_at_mark.size() && free_at_mark[i])
            continue;
        auto* slot = jit_string_slot_ptr(i);
        if (slot == nullptr)
            continue;
        if (slot->on_freelist.load(std::memory_order_acquire) != 0)
            continue;
        if (slot->mint_serial.load(std::memory_order_acquire) > sweep_limit)
            continue;
        // Erase from intern shard BEFORE taking g_string_pool_mtx (zero nested locks).
        if (slot->text.size() <= kStrInternMaxBytes) {
            const std::size_t shard_idx =
                aura::core::TransparentStringHash{}(std::string_view(slot->text)) &
                (kStrInternShards - 1);
            auto& shard = g_string_intern.shard(shard_idx);
            std::scoped_lock slock(shard.mtx);
            if (slot->mint_serial.load(std::memory_order_acquire) > sweep_limit)
                continue;
            auto intern_it = shard.map.find(slot->text);
            if (intern_it != shard.map.end() && intern_it->second == i)
                shard.map.erase(intern_it);
            slot->on_freelist.store(1, std::memory_order_release);
        } else {
            slot->on_freelist.store(1, std::memory_order_release);
        }
        std::string().swap(slot->text);
        newly_freed.push_back(i);
    }
    {
        std::scoped_lock lock(g_string_pool_mtx);
        for (const std::size_t idx : newly_freed)
            g_string_free_list.push_back(idx);
    }
    const auto freed = static_cast<std::uint64_t>(newly_freed.size());
    if (out_freed != nullptr)
        *out_freed = freed;
    return freed;
}
// Issue #4319: test-only tally beside aura_hash_key_eq. Not a metrics
// struct field and not a query key. OpHashRef's probe length is this
// count, not the table capacity.
static std::atomic<std::uint64_t> g_test_hash_key_eq_calls{0};
extern "C" void aura_test_reset_hash_key_eq_calls() noexcept {
    g_test_hash_key_eq_calls.store(0, std::memory_order_relaxed);
}
extern "C" std::uint64_t aura_test_hash_key_eq_calls() noexcept {
    return g_test_hash_key_eq_calls.load(std::memory_order_relaxed);
}
extern "C" int64_t aura_hash_key_eq(int64_t stored_key, int64_t search_key) {
    g_test_hash_key_eq_calls.fetch_add(1, std::memory_order_relaxed);
    // Identical bits return before any pool lock.
    if (stored_key == search_key)
        return 1;
    using aura::compiler::types::is_fixnum_hot;
    using aura::compiler::types::is_string_v2_hot;
    using aura::compiler::types::string_idx_raw_v2;
    // Issue #4318: v2 strings decode with string_idx_raw_v2. The pre-shift
    // `key <= -9e18` threshold treated idx 0 as a fixnum and idx n as 4*n-2.
    const bool ss = is_string_v2_hot(stored_key);
    const bool qs = is_string_v2_hot(search_key);
    if (ss && qs) {
        const auto si = static_cast<std::size_t>(string_idx_raw_v2(stored_key));
        const auto qi = static_cast<std::size_t>(string_idx_raw_v2(search_key));
        {
            // Issue #6064: lock-free paged slot read (no g_string_pool_mtx needed).
            const std::size_t pool_n = g_string_pool_size.load(std::memory_order_acquire);
            if (si < pool_n && qi < pool_n) {
                const auto* stored_slot = jit_string_slot_ptr(si);
                const auto* query_slot = jit_string_slot_ptr(qi);
                if (stored_slot != nullptr && query_slot != nullptr)
                    return (stored_slot->text == query_slot->text) ? 1 : 0;
            }
        }
        // Fallback: evaluator heap comparison (converted keys).
        if (g_hash_str_eq_fn)
            return g_hash_str_eq_fn(stored_key, search_key);
        return 0;
    }
    // Distinct fixnums (including make_int(1), raw 2, low2 == 2) are not
    // strings. Do not index the pool.
    if (is_fixnum_hot(stored_key) && is_fixnum_hot(search_key))
        return 0;
    return 0;
}
// === Reset runtime state (for session isolation) ===
// Issue #136: clears g_string_pool and g_float_pool in addition
// to the existing clear list. Previously these grew without
// bound across sessions, leaking memory in long-running
// processes (serve-async, fuzz, multi-session).
// Issue #137: also frees the hash tables in g_hash_tables.
// These are created by the `hash` primitive in
// evaluator partition TUs and only freed by the (gc-heap)
// primitive. Test scripts that use `hash` without calling
// `gc-heap` leak these tables, which LeakSanitizer flags.
// For long-running processes (serve-async, fuzz) the
// hash tables would also accumulate. Now they're freed
// here, so the function is safe to call at process exit.
void aura_reset_runtime() {
    std::unique_lock<std::shared_mutex> tlock(g_closure_table_mtx);
    g_closure_func_ids.clear();
    g_closure_envs.clear();
    // Issue #1310: free malloc'd arena-mode env buffers (pre-#1310 used
    // TL bump allocator so clear() leaked permanently per thread).
    for (int64_t* p : g_arena_closure_envs) {
        if (p)
            ::aura::core::c_free(p);
    }
    g_arena_closure_envs.clear();
    g_arena_closure_env_sizes.clear(); // Issue #1302
    g_closure_is_arena.clear();        // Issue #1309
    g_closure_names.clear();
    g_closure_freed.clear();     // Issue #1361
    g_closure_free_list.clear(); // Issue #1361
    // Parallel columns added after #1361 must be cleared too or the
    // next alloc's assert_closure_vectors_consistent sees a desync
    // (func_ids empty while these still hold stale rows).
    g_closure_bridge_epochs.clear();       // Issue #1508
    g_closure_table_epochs.clear();        // Issue #3471
    g_closure_defuse_versions.clear();     // Issue #1508
    g_closure_stable_func_ids.clear();     // Issue #2092
    g_closure_must_deopt.clear();          // Issue #2128
    g_closure_remount_fail_sticky.clear(); // Issue #4417
    g_closure_slot_foreign.clear();        // Issue #4418
    g_closure_linear_state.clear();        // Issue #2129
    g_closure_cow_gens.clear();            // Issue #2547
    g_closure_env_gen.clear();             // Issue #2272
    for (int i = 0; i < CLOSURE_CACHE_SIZE; ++i)
        clear_closure_cache_entry(g_closure_cache[i]);
    g_jit_fns_overflow.clear(); // Issue #1304
    g_jit_fns_by_name.clear();
    g_ir_func_define_names.clear(); // Issue #4405
    g_cell_heap.clear();
    note_cell_heap_write_(); // Issue #4601: a reset invalidates JIT cell caches
    // Issue #4093: tenant stamps die with the slots (a stale stamp must
    // never survive a reset and re-attach to a reused index).
    g_cell_tenants.clear();
    // Issue #195: per-fiber exception state — replaced
    // the old thread_local g_ex_stack.clear() with a call
    // to the new per-fiber clear function.
    aura_exception_clear_all();
    g_pair_slots.clear();
    // Issue #4057: owner stamps die with the slots they describe — a stale
    // stamp must never survive a reset and re-attach to a reused index.
    g_pair_slot_tenants.clear();
    std::memset(g_jit_fns, 0, sizeof(g_jit_fns));
    // Issue #136: clear string and float pools. They grow on
    // every aura_alloc_string / aura_alloc_float call, with no
    // built-in shrink. For long-running processes (serve-async
    // sessions, fuzz iterations, multi-session tests) this is
    // a real memory leak. The pools keep their allocated
    // capacity for reuse; only the size counters reset.
    // Issue #1306/#1307: lock pools during clear.
    {
        g_string_pool_reset_epoch.fetch_add(1, std::memory_order_release);
        g_string_intern.clear(); // Issue #2577 / #6064
        std::scoped_lock lock(g_string_pool_mtx);
        const std::size_t old_n = g_string_pool_size.exchange(0, std::memory_order_acq_rel);
        for (std::size_t i = 0; i < old_n; ++i) {
            if (auto* slot = jit_string_slot_ptr(i)) {
                std::string().swap(slot->text);
                slot->mint_serial.store(0, std::memory_order_relaxed);
                slot->on_freelist.store(1, std::memory_order_relaxed);
            }
        }
        g_string_free_list.clear();
        g_string_mint_serial_next.store(0, std::memory_order_relaxed);
        g_string_alloc_since_gc.store(0, std::memory_order_relaxed);
        g_string_gc_next.store(kStringGcStride, std::memory_order_relaxed);
    }
    {
        std::scoped_lock lock(g_float_pool_mtx);
        for (auto& slot : g_float_chunks) {
            if (auto* chunk = slot.exchange(nullptr, std::memory_order_acq_rel))
                delete chunk;
        }
        g_float_pool_size.store(0, std::memory_order_release);
        g_float_tenants.clear();
        g_float_on_freelist.clear();
        g_float_free_by_owner.clear();
        g_float_free_count = 0;
        g_float_mint_serial.clear();
        g_float_mint_serial_next = 0;
    }
    // Issue #137: free hash tables. The `hash` primitive
    // (evaluator_eval_flat.cpp) creates these via FlatHashTable::create
    // and stores them in g_hash_tables; they're normally only
    // freed by the (gc-heap) primitive. Test scripts that
    // create a hash and exit without calling gc-heap (e.g. all
    // 33 hash tests in tests/run-tests.sh) leak these tables,
    // which LeakSanitizer flags as false-positive failures.
    // Freeing here makes the function safe to call at process
    // exit (or between serve-async sessions).
    const std::scoped_lock registry_lock(aura_hash_registry_mutex());
    for (auto* fht : g_hash_tables)
        FlatHashTable::destroy(fht);
    g_hash_tables.clear();
    // Issue #4093: tenant stamps die with the tables (same no-stale-stamp
    // rule as the cell reset above).
    g_hash_tenants.clear();
    // Clear closure inline cache (again after hash free — keep even gens)
    for (int i = 0; i < CLOSURE_CACHE_SIZE; ++i)
        clear_closure_cache_entry(g_closure_cache[i]);
    // Keep prim table (registered once)
    // Clear JIT function entries but NOT prim table
    for (int i = 0; i < kJitPrimaryFnSlots; ++i)
        g_jit_fns[i] = {nullptr, 0, 0, 0};
}
// === Issue #195: C personality function scaffold ===
//
// This is the C personality function that LLVM's unwind
// runtime calls when a JIT-compiled function throws an
// exception via `invoke`. The signature is the standard
// Itanium C++ ABI personality function:
//
//   _Unwind_Reason_Code personality(int version,
//                                 _Unwind_Action actions,
//                                 uint64_t exceptionClass,
//                                 _Unwind_Exception* exceptionInfo,
//                                 _Unwind_Context* context);
//
// The function is called twice during exception handling:
//   - Search phase (actions & 1): find a matching handler
//   - Cleanup phase (actions & 2): run destructors
//
// For Aura, the "handler" is determined by walking the
// current fiber's exception state (g_fiber_ex_stacks).
// Each frame's `handler_block` is the IR block id to
// branch to. The search phase checks if the exception's
// class matches any handler; for now we use a single
// "any Aura exception matches" policy, so the first
// handler in the per-fiber ExStack matches.
//
// This is the SCAFFOLD — the full integration with the
// JIT's invoke/landingpad lowering is a separate
// follow-up. The personality function is registered
// via `__attribute__((personality))` in the LLVM IR
// once OpTryBegin/OpTryEnd/OpRaise are updated to emit
// invoke/landingpad.
extern "C" _Unwind_Reason_Code aura_personality(int version, _Unwind_Action actions,
                                                uint64_t exceptionClass,
                                                _Unwind_Exception* exceptionInfo,
                                                _Unwind_Context* context) {
    // Version 1 is the only supported version.
    if (version != 1)
        return _URC_FATAL_PHASE1_ERROR;
    // Check the exception class. Aura exceptions use a custom
    // class identifier (top 8 bytes of the _Unwind_Exception).
    // For now, accept any exception (the policy is "any Aura
    // exception matches the first handler in scope").
    (void)exceptionClass;
    (void)exceptionInfo;
    if (actions & _UA_SEARCH_PHASE) {
        // Search phase: walk the current fiber's ExStack. If any
        // frame has a non-zero handler_block, that handler
        // matches; report _URC_HANDLER_FOUND so the unwinder
        // stops and resumes at the handler.
        if (aura_exception_depth() > 0 && aura_exception_top_handler() != 0) {
            return _URC_HANDLER_FOUND;
        }
        return _URC_CONTINUE_UNWIND;
    }
    if (actions & _UA_CLEANUP_PHASE) {
        // Cleanup phase: for Aura, we don't have C++
        // destructors in JIT-compiled code, so cleanup is a
        // no-op. Return _URC_CONTINUE_UNWIND to continue
        // unwinding the stack until a handler is found.
        return _URC_CONTINUE_UNWIND;
    }
    return _URC_NO_REASON;
}
// Issue #195: helper to throw an Aura exception from JIT-
// compiled code. The JIT's OpRaise lowering would emit an
// `invoke` to this function. The function sets up the
// standard _Unwind_Exception header and calls
// _Unwind_RaiseException, which the unwinder then walks
// the stack via the personality function.
//
// For now, the full integration is deferred (the JIT's
// OpRaise still uses the structured-EH switch-dispatch).
// This is the SCAFFOLD for the future LLVM-native path.
// Issue #811: guest-language exception bridge counter (Aura Raise).
// Process-wide; query:jit-exception-bridge-stats also reads CompilerMetrics.
static std::atomic<std::uint64_t> g_jit_guest_exception_bridge_total{0};
extern "C" std::uint64_t aura_jit_guest_exception_bridge_total() {
    return g_jit_guest_exception_bridge_total.load(std::memory_order_relaxed);
}
extern "C" void aura_throw_exception(uint64_t payload) {
    g_jit_guest_exception_bridge_total.fetch_add(1, std::memory_order_relaxed);
    // The standard _Unwind_Exception header is 8 bytes
    // (exception_class) + a pointer-sized field for the
    // exception_cleanup + cache-aligned user data. Aura
    // uses a static buffer for the header to avoid
    // heap allocation in the throw path.
    static __thread struct {
        _Unwind_Exception header;
        std::uint64_t payload_storage;
    } ex = {};
    // Set the exception class to "AURA" (just a marker).
    ex.header.exception_class = 0x4155524100000000ULL; // "AURA\0\0\0"
    ex.header.exception_cleanup = nullptr;
    ex.payload_storage = payload;
    _Unwind_RaiseException(&ex.header);
}
// Issue #5687: native list primitives over the JIT pair table. std/list's
// sort hands its list to list-sort; the evaluator's list-sort reads pairs_
// first and only falls back to g_pair_slots for ids past pairs_.size()
// (#4567), so a JIT list whose ids are below that reads the wrong heap.
// These implement the primitives on g_pair_slots, which is the heap the
// compiled std code actually uses.
//
// A non-list input (or an improper list) answers kJitListSentinel; the
// caller refuses the call instead of letting an evaluator primitive read a
// JIT pair id out of pairs_. The driver's sentinel path re-runs the program
// in the IR interpreter, which owns the error text for that input.
static constexpr std::int64_t kJitListSentinel = std::numeric_limits<std::int64_t>::min();
static bool jit_list_cell(std::int64_t v, std::int64_t* car, std::int64_t* cdr) {
    if (!aura::compiler::types::is_ref(v) ||
        aura::compiler::types::ref_type(v) != aura::compiler::types::RefPair)
        return false;
    const auto id = aura::compiler::types::ref_index(v);
    if (id >= g_pair_slots.size() || g_pair_slots[id] == nullptr)
        return false;
    if (car)
        *car = g_pair_slots[id]->car;
    if (cdr)
        *cdr = g_pair_slots[id]->cdr;
    return true;
}
extern "C" int aura_jit_pair_car_cdr(std::int64_t v, std::int64_t* car, std::int64_t* cdr) {
    return jit_list_cell(v, car, cdr) ? 1 : 0;
}
static bool jit_list_collect(std::int64_t lst, std::vector<std::int64_t>& out) {
    std::int64_t v = lst;
    while (v != aura::compiler::types::kSpecialVoid) {
        std::int64_t car = 0;
        std::int64_t cdr = 0;
        if (!jit_list_cell(v, &car, &cdr))
            return false;
        out.push_back(car);
        v = cdr;
    }
    return true;
}
static std::int64_t jit_list_build(const std::vector<std::int64_t>& elems) {
    std::int64_t out = aura::compiler::types::kSpecialVoid;
    for (auto it = elems.rbegin(); it != elems.rend(); ++it)
        out = aura_alloc_pair(*it, out);
    return out;
}
extern "C" std::int64_t aura_jit_list(const std::int64_t* args, std::int64_t n) {
    std::int64_t out = aura::compiler::types::kSpecialVoid;
    for (std::int64_t i = n - 1; i >= 0; --i)
        out = aura_alloc_pair(args[i], out);
    return out;
}
extern "C" std::int64_t aura_jit_list_length(std::int64_t lst) {
    std::int64_t n = 0;
    std::int64_t v = lst;
    while (v != aura::compiler::types::kSpecialVoid) {
        std::int64_t cdr = 0;
        if (!jit_list_cell(v, nullptr, &cdr))
            return kJitListSentinel;
        v = cdr;
        ++n;
    }
    return n << 1; // fixnum encoding
}
extern "C" std::int64_t aura_jit_list_append(const std::int64_t* args, std::int64_t n) {
    if (n <= 0)
        return aura::compiler::types::kSpecialVoid;
    std::int64_t out = args[n - 1];
    for (std::int64_t i = n - 2; i >= 0; --i) {
        std::vector<std::int64_t> elems;
        if (!jit_list_collect(args[i], elems))
            return kJitListSentinel;
        for (auto it = elems.rbegin(); it != elems.rend(); ++it)
            out = aura_alloc_pair(*it, out);
    }
    return out;
}
extern "C" std::int64_t aura_jit_list_sort(std::int64_t a, std::int64_t b) {
    // list-sort accepts both (list-sort list less?) and (list-sort less? list)
    // (the evaluator swaps on "first is a procedure, second is not"). std's
    // sort passes (list less?), but a direct call may pass either order.
    std::vector<std::int64_t> buf;
    std::int64_t less = b;
    if (!jit_list_collect(a, buf)) {
        buf.clear();
        if (!jit_list_collect(b, buf))
            return kJitListSentinel;
        less = a;
    }
    bool failed = false;
    const auto before = [&](std::int64_t x, std::int64_t y) {
        if (failed)
            return false;
        std::int64_t argv[2] = {x, y};
        const std::int64_t r = aura_closure_dispatch_native_checked(less, argv, 2);
        if (aura_jit_take_prologue_deopt_sentinel() != 0) {
            failed = true;
            return false;
        }
        if (aura::compiler::types::is_ref(r) &&
            aura::compiler::types::ref_type(r) == aura::compiler::types::RefError) {
            failed = true;
            return false;
        }
        return r != aura::compiler::types::kSpecialFalse;
    };
    std::stable_sort(buf.begin(), buf.end(), before);
    if (failed)
        return kJitListSentinel;
    return jit_list_build(buf);
}
// Issue #5724: native foldl over the JIT pair table. std/list's helpers
// (sum/count/...) call the higher-order foldl primitive; the evaluator's
// foldl would hand a JIT closure word to apply_closure, which cannot
// dispatch it, so the whole program used to fall back to the IR. Walk
// g_pair_slots and call the folding function through the native closure
// dispatch instead.
extern "C" std::int64_t aura_jit_foldl(std::int64_t fn, std::int64_t acc, std::int64_t lst) {
    std::int64_t v = lst;
    while (v != aura::compiler::types::kSpecialVoid) {
        std::int64_t elem = 0;
        std::int64_t cdr = 0;
        if (!jit_list_cell(v, &elem, &cdr))
            return kJitListSentinel;
        std::int64_t argv[2] = {acc, elem};
        acc = aura_closure_dispatch_native_checked(fn, argv, 2);
        if (aura_jit_take_prologue_deopt_sentinel() != 0)
            return kJitListSentinel;
        if (aura::compiler::types::is_ref(acc) &&
            aura::compiler::types::ref_type(acc) == aura::compiler::types::RefError)
            return kJitListSentinel;
        v = cdr;
    }
    return acc;
}
// Issue #5724: native map/filter over the JIT pair table. Like foldl, the
// evaluator versions hand the list to apply_closure and cannot dispatch a
// JIT closure.
extern "C" std::int64_t aura_jit_map(std::int64_t fn, std::int64_t lst) {
    std::vector<std::int64_t> out;
    std::int64_t v = lst;
    while (v != aura::compiler::types::kSpecialVoid) {
        std::int64_t elem = 0;
        std::int64_t cdr = 0;
        if (!jit_list_cell(v, &elem, &cdr))
            return kJitListSentinel;
        std::int64_t argv[1] = {elem};
        const std::int64_t r = aura_closure_dispatch_native_checked(fn, argv, 1);
        if (aura_jit_take_prologue_deopt_sentinel() != 0)
            return kJitListSentinel;
        if (aura::compiler::types::is_ref(r) &&
            aura::compiler::types::ref_type(r) == aura::compiler::types::RefError)
            return kJitListSentinel;
        out.push_back(r);
        v = cdr;
    }
    return jit_list_build(out);
}
extern "C" std::int64_t aura_jit_filter(std::int64_t pred, std::int64_t lst) {
    std::vector<std::int64_t> out;
    std::int64_t v = lst;
    while (v != aura::compiler::types::kSpecialVoid) {
        std::int64_t elem = 0;
        std::int64_t cdr = 0;
        if (!jit_list_cell(v, &elem, &cdr))
            return kJitListSentinel;
        std::int64_t argv[1] = {elem};
        const std::int64_t r = aura_closure_dispatch_native_checked(pred, argv, 1);
        if (aura_jit_take_prologue_deopt_sentinel() != 0)
            return kJitListSentinel;
        if (aura::compiler::types::is_ref(r) &&
            aura::compiler::types::ref_type(r) == aura::compiler::types::RefError)
            return kJitListSentinel;
        if (r != aura::compiler::types::kSpecialFalse)
            out.push_back(elem);
        v = cdr;
    }
    return jit_list_build(out);
}
} // extern "C"
