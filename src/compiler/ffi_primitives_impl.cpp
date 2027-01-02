// ffi_primitives_impl.cpp — Implementation of the FFI
// primitives extracted from evaluator partition TUs
// (Issue #131).
//
// The C FFI state (loaded libraries, registered C
// functions) was previously file-scope statics in
// the monolithic evaluator TU. Now it's per-FFIRuntime, allowing
// multiple evaluators with independent FFI state.

module;
#include "core/scale_constants.hh"
#include "compiler/ext_host_frame.hh"     // Issue #6164: fiber-local ext host frame
#include "compiler/ffi_addr.hh"           // #4936 named FFI address conversions
#include "compiler/locked_string_heap.hh" // Issue #4543

#include <cstdio>
#include <dlfcn.h>
#include <sys/epoll.h> // Issue #5702: wait_fd event bits
#include "compiler/ffi_hot_path.hh"
#include "compiler/codec_inflight_roots.hh" // Issue #5841: ext call value roots
#include "compiler/gc_roots.hh"             // Issue #6135: Rooted / RootSpan RAII handles
#include "../../lib/rt/ext_loader.h"        // Issue #5699: shared aura_ext loader
#include "compiler/value_tags.h"            // Issue #4532: ffi closure id namespace
#include "compiler/typed_mutation_audit.h"
#include "compiler/scope_policy.hh"
#include "core/agent_security.hh"
#include "core/allocator_reclaim.hh"
#include <format>
#include "core/security_event.hh"
#include "core/security_event_wal.hh"
#include "core/densify_consistency_report.h"
#include "core/gc_hooks.h" // Issue #2005: ffi_pin_defer_active + arm/release
#include "core/moving_densify_health.hh"
#include "core/ownership.hh" // #4936 c_alloc / c_free
#include "core/perf_obs.hh"  // #5720: bytes allocation accounting

module aura.compiler.ffi_primitives;

import std;
import aura.compiler.value;
import aura.core.arena; // Issue #3274: note_ffi_opaque_alias_densify_cover (slot+canary triad)
import aura.core.lifetime_pin; // Issue #2005: (ffi:pin-buffer)

// (Issue #131 / #1354 / #1560).
//
// The C FFI state is per-FFIRuntime.
// Issue #2626: render-loop FfiRenderHotpathGuard / render_ffi registry removed.

namespace aura::compiler {
using EvalValue = types::EvalValue;
using namespace aura::compiler::types;

// Issue #5717: publish FFI function descriptors to the JIT fast-dispatch table
// (weak so non-JIT light targets link without aura_jit_runtime.cpp).
extern "C" void aura_jit_register_ffi_fast_desc(const void* owner_sh, std::uint64_t fidx,
                                                void* fn_ptr, int ret_type, const int* arg_types,
                                                std::size_t nargs) __attribute__((weak));
// Issue #6010: current JIT fast-path owner key (string_heap pointer), used to
// resolve the owning Evaluator's ext host binding when a JIT frame calls an
// extension outside the evaluator eval_flat scope.
extern "C" const void* aura_jit_get_ffi_fast_owner() noexcept __attribute__((weak));

// Issue #3175: pin-count stays as a C++ body; SlimSurface scans add() only.
template <typename... Ts> void sink_query_prim(std::string_view name, Ts&&...) {
    (void)name;
}

// No-op stand-in after TUI/render hotpath removal (#2626).
struct FfiRenderHotpathGuard {
    FfiRenderHotpathGuard() = default;
};

// Issue #4396: production c-struct must not memcpy a densify-old opaque
// after Moving recycle and before the live container store. In-flight
// covers the recycle→publish gap (a previous green window still allows
// mutate). A red window refuses the same way. Soft/Off: first line.
// Not the apply LCP / remap / seq-skip chain.
[[nodiscard]] bool production_c_struct_densify_old_refuse(const void* eval_id) noexcept {
    if (!aura::compiler::typed_audit::production_defaults_active())
        return false;
    if (aura::core::densify_consistency::densify_in_flight_for(eval_id))
        return true;
    using namespace aura::core::moving_densify_health;
    return !window_would_allow_mutate(
        g_last_had_moving_densify.load(std::memory_order_relaxed) != 0,
        g_last_pin_contract_held.load(std::memory_order_relaxed) != 0,
        g_last_moving_incomplete_remap.load(std::memory_order_relaxed) != 0,
        g_last_untracked_kept.load(std::memory_order_relaxed),
        g_last_root_remap_fail_total.load(std::memory_order_relaxed));
}

// Issue #4416: the #4396 refuse is a check-then-act. After it returns, the
// opaque_heap_ element is only a local. Production copies that element
// under alloc_storage_lock_ (the mutex densify rewrite holds) and drops
// the lock before any #3210 canary acquire — live_compact holds the canary
// mutex and then takes alloc. bind_temporary_moving_live_ptr_any_arena
// either notes the address so Moving entry soft-gates, or blocks until
// recycle publishes the chased address and notes that. own_noted keeps the
// note until the caller finishes memcpy and interior registration.
// A refuse after the bind, or a Moving feature that could not note
// (sticky densify-off: bind is a no-op, #3123 can still recycle),
// fail-closes: do not memcpy. Creation-point observe / arm_observe is not
// this cover. Soft/Off: production_defaults_active is false — unlocked
// load, no canary, no alloc lock.
[[nodiscard]] bool production_c_struct_hold_base(std::vector<void*>* oh, std::uint64_t oi,
                                                 std::recursive_mutex* alloc_mu,
                                                 const void* eval_id, char*& base_out,
                                                 aura::ast::TemporaryMovingLivePtrCanary& canary) {
    if (!aura::compiler::typed_audit::production_defaults_active()) {
        if (oi >= oh->size() || !(*oh)[oi])
            return false;
        base_out = static_cast<char*>((*oh)[oi]);
        return true;
    }
    void* raw = nullptr;
    if (alloc_mu != nullptr) {
        std::scoped_lock<std::recursive_mutex> alloc(*alloc_mu);
        if (oi >= oh->size() || !(*oh)[oi])
            return false;
        raw = (*oh)[oi];
    } else {
        if (oi >= oh->size() || !(*oh)[oi])
            return false;
        raw = (*oh)[oi];
    }
    if (production_c_struct_densify_old_refuse(eval_id))
        return false;
    bool noted = false;
    void* bound = aura::ast::bind_temporary_moving_live_ptr_any_arena(raw, &noted);
    if (noted)
        canary.own_noted(bound);
    else if (aura::ast::moving_compact_feature_enabled() != 0)
        return false;
    if (production_c_struct_densify_old_refuse(eval_id))
        return false;
    base_out = static_cast<char*>(bound);
    return true;
}

void FFIRuntime::register_primitives(
    RegisterFn add, ::aura::compiler::LockedStringHeap* string_heap,
    std::vector<void*>* opaque_heap,
    std::array<std::uint64_t, ::aura::scale::kBits16>* coverage_counters) {
    // Issue #3176: Evaluator ctor wraps `add` so c-* names go to
    // defer_std_host_prim (installed on require std/ffi + kEffectFfi).
    // Issue #5033: registration order is the original single-function order.
    register_library_primitives(add, string_heap, opaque_heap, coverage_counters);
    register_opaque_primitives(add, string_heap, opaque_heap, coverage_counters);
    register_struct_primitives(add, string_heap, opaque_heap, coverage_counters);
    register_pin_primitives(add);
}

// Issue #6010 / #6164: per-Evaluator host bindings that follow the logical
// fiber across worker thread switches (via Fiber::ext_host_binding_), falling
// back to a thread-local head outside a fiber. Intrusive stack frames avoid
// heap allocation and fiber-switch copying. The registry lets JIT-fast
// extension calls find the owning Evaluator from aura_jit_get_ffi_fast_owner()'s
// string_heap key; unregister runs in ~Evaluator so destruction cannot leave
// dangling host pointers.
namespace {
    struct ExtHostBinding {
        FFIRuntime* runtime = nullptr;
        ::aura::compiler::LockedStringHeap* strings = nullptr;
        std::vector<void*>* opaques = nullptr;
    };
    extern "C" void** aura_ext_current_host_slot() noexcept __attribute__((weak));
    thread_local void* t_ext_host_head = nullptr;
    std::mutex g_ext_host_registry_mu;
    std::unordered_map<const void*, ExtHostBinding> g_ext_host_registry;
    std::atomic<std::uint64_t> g_ext_host_registry_gen{0};
    thread_local const void* t_ext_lookup_owner = nullptr;
    thread_local std::uint64_t t_ext_lookup_gen = 0;
    thread_local ExtHostBinding t_ext_lookup_binding{};
    // Perf-gate follow-up: JIT-fast ext calls run outside an Evaluator eval_flat
    // scope. Resolving/pushing a binding per call added ~10 ns to every
    // ext call; the JIT owner setter primes this thread-local binding once
    // and hot calls only validate its registry generation.
    thread_local ExtHostBinding t_ext_implicit_binding{};
    thread_local std::uint64_t t_ext_implicit_gen = 0;
    thread_local bool t_ext_implicit_valid = false;

    [[nodiscard]] void** ext_host_fiber_slot() noexcept {
        if (aura_ext_current_host_slot != nullptr)
            return aura_ext_current_host_slot();
        return nullptr;
    }
    [[nodiscard]] void** ext_host_head_slot() noexcept {
        if (void** slot = ext_host_fiber_slot(); slot != nullptr)
            return slot;
        return &t_ext_host_head;
    }
    [[nodiscard]] const AuraExtHostFrame* ext_host_current_frame() noexcept {
        return static_cast<const AuraExtHostFrame*>(*ext_host_head_slot());
    }
    [[nodiscard]] ExtHostBinding ext_host_current_binding_value() noexcept {
        if (const auto* frame = ext_host_current_frame(); frame != nullptr) {
            return ExtHostBinding{
                static_cast<FFIRuntime*>(frame->runtime),
                static_cast<::aura::compiler::LockedStringHeap*>(frame->strings),
                static_cast<std::vector<void*>*>(frame->opaques),
            };
        }
        if (t_ext_implicit_valid) {
            if (g_ext_host_registry_gen.load(std::memory_order_acquire) == t_ext_implicit_gen)
                return t_ext_implicit_binding;
            t_ext_implicit_valid = false;
        }
        return ExtHostBinding{};
    }
    [[nodiscard]] FFIRuntime* ext_host_runtime() noexcept {
        if (const auto* frame = ext_host_current_frame(); frame != nullptr)
            return static_cast<FFIRuntime*>(frame->runtime);
        return ext_host_current_binding_value().runtime;
    }
    [[nodiscard]] ::aura::compiler::LockedStringHeap* ext_host_strings() noexcept {
        if (const auto* frame = ext_host_current_frame(); frame != nullptr)
            return static_cast<::aura::compiler::LockedStringHeap*>(frame->strings);
        return ext_host_current_binding_value().strings;
    }
    [[nodiscard]] std::vector<void*>* ext_host_opaques() noexcept {
        if (const auto* frame = ext_host_current_frame(); frame != nullptr)
            return static_cast<std::vector<void*>*>(frame->opaques);
        return ext_host_current_binding_value().opaques;
    }
    [[nodiscard]] bool ext_host_push_frame_if_needed_impl(AuraExtHostFrame* frame, void* runtime,
                                                          void* strings, void* opaques) noexcept {
        contract_assert(frame != nullptr);
        void** slot = ext_host_head_slot();
        const auto* cur = static_cast<const AuraExtHostFrame*>(*slot);
        if (cur != nullptr && cur->runtime == runtime && cur->strings == strings &&
            cur->opaques == opaques)
            return false;
        frame->runtime = runtime;
        frame->strings = strings;
        frame->opaques = opaques;
        frame->prev = cur;
        *slot = frame;
        return true;
    }
    void ext_host_pop_frame_impl(const AuraExtHostFrame* frame) noexcept {
        contract_assert(frame != nullptr);
        void** slot = ext_host_head_slot();
        contract_assert(*slot == frame);
        if (*slot == frame)
            *slot = const_cast<AuraExtHostFrame*>(frame->prev);
    }
    [[nodiscard]] ExtHostBinding ext_host_lookup_by_owner(const void* owner) noexcept {
        const auto gen = g_ext_host_registry_gen.load(std::memory_order_acquire);
        if (owner == t_ext_lookup_owner && gen == t_ext_lookup_gen)
            return t_ext_lookup_binding;
        ExtHostBinding found{};
        std::uint64_t found_gen = gen;
        {
            std::scoped_lock lock(g_ext_host_registry_mu);
            auto it = g_ext_host_registry.end();
            if (owner != nullptr)
                it = g_ext_host_registry.find(owner);
            if (it != g_ext_host_registry.end()) {
                found = it->second;
            } else if (owner == nullptr && g_ext_host_registry.size() == 1) {
                found = g_ext_host_registry.begin()->second;
            }
            found_gen = g_ext_host_registry_gen.load(std::memory_order_acquire);
        }
        t_ext_lookup_owner = owner;
        t_ext_lookup_gen = found_gen;
        t_ext_lookup_binding = found;
        return found;
    }
    void ext_host_set_implicit_binding(const void* owner) noexcept {
        if (owner == nullptr) {
            t_ext_implicit_valid = false;
            return;
        }
        const ExtHostBinding found = ext_host_lookup_by_owner(owner);
        t_ext_implicit_binding = found;
        t_ext_implicit_gen = g_ext_host_registry_gen.load(std::memory_order_acquire);
        t_ext_implicit_valid = found.runtime != nullptr;
    }
    [[nodiscard]] ExtHostBinding ext_host_resolve_binding() noexcept {
        if (const ExtHostBinding cur = ext_host_current_binding_value(); cur.runtime != nullptr)
            return cur;
        const void* owner = nullptr;
        if (aura_jit_get_ffi_fast_owner != nullptr)
            owner = aura_jit_get_ffi_fast_owner();
        if (owner != nullptr)
            return ext_host_lookup_by_owner(owner);
        return ext_host_lookup_by_owner(nullptr);
    }
    class ExtHostBindingScope {
    public:
        explicit ExtHostBindingScope(const ExtHostBinding& binding) noexcept {
            if (binding.runtime != nullptr)
                pushed_ = ext_host_push_frame_if_needed_impl(&frame_, binding.runtime,
                                                             binding.strings, binding.opaques);
        }
        ~ExtHostBindingScope() {
            if (pushed_)
                ext_host_pop_frame_impl(&frame_);
        }
        ExtHostBindingScope(const ExtHostBindingScope&) = delete;
        ExtHostBindingScope& operator=(const ExtHostBindingScope&) = delete;

    private:
        AuraExtHostFrame frame_{};
        bool pushed_ = false;
    };
    // Hot-path scope for aura_ext_invoke: if a fiber binding is already active
    // (or outside a fiber, a stack/implicit binding is active), both constructor
    // and destructor are no-ops. Inside a fiber without a frame (e.g. JIT-fast
    // call outside eval_flat), binds the fiber slot so wait_fd cross-worker
    // resumes retain the host binding (#6164).
    class ExtHostCallScope {
    public:
        ExtHostCallScope() noexcept {
            if (void** fiber_slot = ext_host_fiber_slot(); fiber_slot != nullptr) {
                if (*fiber_slot != nullptr)
                    return;
                const ExtHostBinding binding = ext_host_resolve_binding();
                if (binding.runtime != nullptr)
                    pushed_ = ext_host_push_frame_if_needed_impl(&frame_, binding.runtime,
                                                                 binding.strings, binding.opaques);
                return;
            }
            if (ext_host_current_binding_value().runtime != nullptr)
                return;
            const ExtHostBinding binding = ext_host_resolve_binding();
            if (binding.runtime != nullptr)
                pushed_ = ext_host_push_frame_if_needed_impl(&frame_, binding.runtime,
                                                             binding.strings, binding.opaques);
        }
        ~ExtHostCallScope() {
            if (pushed_)
                ext_host_pop_frame_impl(&frame_);
        }
        ExtHostCallScope(const ExtHostCallScope&) = delete;
        ExtHostCallScope& operator=(const ExtHostCallScope&) = delete;

    private:
        AuraExtHostFrame frame_{};
        bool pushed_ = false;
    };

    // ── Issue #5702: BLOCKING calls on an offload thread ─────────────
    // A pool thread must not touch evaluator heaps: a float, error, or
    // handle minted there has no tenant and no root, and a collection can
    // take it before the fiber resumes. While a call runs off the fiber the
    // host serves the arguments from a copy taken on the calling thread and
    // records each value the primitive mints as a pending word
    // (AURA_EXT_PENDING_KIND). The calling thread mints the real value when
    // the call returns; pending handles that are not returned are finalized.
    struct ExtPending {
        // Issue #5842: Bytes keeps its copy in text; ExternalBytes keeps the
        // extension's buffer (ptr, len) and its release(cookie).
        enum class Kind : std::uint8_t {
            String,
            Float,
            Error,
            Handle,
            Bytes,
            ExternalBytes,
            Vector, // Issue #5841: items are words of this call
            List,
        };
        Kind kind = Kind::String;
        std::string text;
        double number = 0.0;
        void* ptr = nullptr;
        void (*finalizer)(void*) = nullptr;
        std::size_t len = 0;
        void* cookie = nullptr;
        std::vector<aura_v> items;
        bool resolved = false;
    };

    struct ExtOffloadCall {
        std::unordered_map<std::int64_t, std::string> strings;
        // Issue #5842: copies of bytes arguments, served by bytes_view.
        std::unordered_map<std::int64_t, std::string> bytes;
        std::unordered_map<std::int64_t, double> floats;
        std::unordered_map<std::int64_t, void*> handles;
        // Issue #6165: deque keeps pending string/bytes views stable across push_back.
        std::deque<ExtPending> pending;
    };

    // Set on the thread that runs a BLOCKING primitive for its duration.
    thread_local ExtOffloadCall* g_ext_call = nullptr;
    // Set on a pool thread running a host offload(fn, arg): no host calls.
    thread_local bool g_ext_no_host = false;

    constexpr long long kExtPendingLow8 = AURA_IMM_LOW8(AURA_EXT_PENDING_KIND);

    ExtPending* ext_pending_at(aura_v value) {
        if (g_ext_call == nullptr || (value & ::aura::scale::kMaskFF) != kExtPendingLow8)
            return nullptr;
        const auto index = static_cast<std::size_t>(AURA_IMM_PAYLOAD(value));
        if (index >= g_ext_call->pending.size())
            return nullptr;
        return &g_ext_call->pending[index];
    }

    aura_v ext_defer(ExtPending item) {
        try {
            g_ext_call->pending.push_back(std::move(item));
            return static_cast<aura_v>(
                AURA_IMM(AURA_EXT_PENDING_KIND, g_ext_call->pending.size() - 1));
        } catch (const std::exception&) {
            return AURA_V_VOID;
        }
    }

    extern "C" const char* aura_jit_pool_string(std::size_t index);
    extern "C" const char* aura_jit_pool_string_len(std::size_t index, std::size_t* out_len);
} // namespace

// Issue #6010 / #6164: evaluator-side scope hooks and teardown registration.
extern "C" bool aura_ext_host_push_frame_if_needed(AuraExtHostFrame* frame, void* runtime,
                                                   void* strings, void* opaques) noexcept {
    return ext_host_push_frame_if_needed_impl(frame, runtime, strings, opaques);
}

extern "C" void aura_ext_host_pop_frame(const AuraExtHostFrame* frame) noexcept {
    ext_host_pop_frame_impl(frame);
}

extern "C" void aura_ext_unregister_host(void* strings) noexcept {
    std::scoped_lock lock(g_ext_host_registry_mu);
    g_ext_host_registry.erase(strings);
    g_ext_host_registry_gen.fetch_add(1, std::memory_order_release);
}

extern "C" void aura_ext_host_update_jit_owner(const void* owner) noexcept {
    ext_host_set_implicit_binding(owner);
}

// evaluator_primitives_bytes.cpp: the std/bytes owner block's finalizer.
extern "C" void aura_bytes_block_free(void* p);
namespace {
    extern "C" std::int64_t aura_alloc_string(const char* text);
    extern "C" std::int64_t aura_alloc_string_len(const char* bytes, std::size_t len);
    extern "C" std::int64_t aura_alloc_float(double number);
    extern "C" void aura_alloc_floats(const double* values, std::size_t n, std::int64_t* out);
    extern "C" double aura_float_ref(std::int64_t value);
    // Perf-gate follow-up: open the deferred codec-inflight root frame when a
    // host mint actually runs, not for every allocation-free ext call (the
    // eager ScopedFrame took the registry mutex + hash insert/erase per call).
    void ext_ensure_roots_frame();

    aura_v ext_host_error(const char* message) {
        const char* text = message != nullptr ? message : "extension error";
        if (ext_host_runtime() != nullptr)
            return ext_host_runtime()->raise_stale_opaque(text).val;
        return AURA_V_VOID;
    }

    extern "C" aura_v aura_ext_host_make_float(double number);

    extern "C" aura_v aura_ext_host_make_int(std::int64_t number) {
        if (number > AURA_FIXNUM_MAX || number < AURA_FIXNUM_MIN)
            return aura_ext_host_make_float(static_cast<double>(number));
        return static_cast<aura_v>(static_cast<std::uint64_t>(number) << 1);
    }

    extern "C" int aura_ext_host_as_int(aura_v value, std::int64_t* out) {
        if (out == nullptr || !AURA_IS_FIXNUM(value))
            return -1;
        *out = static_cast<std::int64_t>(static_cast<std::uint64_t>(value) >> 1);
        return 0;
    }

    extern "C" aura_v aura_ext_host_make_float(double number) {
        if (g_ext_no_host)
            return AURA_V_VOID;
        if (g_ext_call != nullptr) {
            ExtPending item;
            item.kind = ExtPending::Kind::Float;
            item.number = number;
            return ext_defer(std::move(item));
        }
        return aura_alloc_float(number);
    }

    extern "C" int aura_ext_host_as_float(aura_v value, double* out) {
        if (out == nullptr || g_ext_no_host)
            return -1;
        if (g_ext_call != nullptr) {
            if (const auto* item = ext_pending_at(value);
                item != nullptr && item->kind == ExtPending::Kind::Float) {
                *out = item->number;
                return 0;
            }
            const auto found = g_ext_call->floats.find(value);
            if (found == g_ext_call->floats.end())
                return -1;
            *out = found->second;
            return 0;
        }
        if (!AURA_IS_FLOAT(value))
            return -1;
        *out = aura_float_ref(value);
        return 0;
    }

    void ext_keep_eval(aura_v value); // Issue #5841, defined below
    [[nodiscard]] int current_ext_string_mode() noexcept;

    extern "C" aura_v aura_ext_host_make_string(const char* bytes, std::size_t len) {
        try {
            if (g_ext_no_host)
                return AURA_V_VOID;
            if (g_ext_call != nullptr) {
                ExtPending item;
                item.text.assign(bytes != nullptr ? bytes : "", bytes != nullptr ? len : 0);
                return ext_defer(std::move(item));
            }
            if (current_ext_string_mode() == 1)
                return aura_alloc_string_len(bytes != nullptr ? bytes : "",
                                             bytes != nullptr ? len : 0);
            ext_ensure_roots_frame();
            if (ext_host_strings() == nullptr)
                return AURA_V_VOID;
            const std::string_view text(bytes != nullptr ? bytes : "", bytes != nullptr ? len : 0);
            // Issue #5856: the evaluator's one-lock unindexed mint when the
            // runtime installed it (the content-index probe was ~1/3 of a
            // make_string).
            const aura_v out =
                ext_host_runtime() != nullptr && ext_host_runtime()->has_ext_string()
                    ? ext_host_runtime()->ext_string(text).val
                    : types::make_string(ext_host_strings()->mint(std::string(text))).val;
            ext_keep_eval(out); // Issue #5841
            return out;
        } catch (const std::bad_alloc&) {
            return ext_host_error("make_string: out of memory");
        } catch (const std::exception&) {
            return ext_host_error("make_string: failed");
        }
    }

    extern "C" int aura_ext_host_string_data(aura_v value, const char** data, std::size_t* len) {
        try {
            if (data == nullptr || g_ext_no_host)
                return -1;
            if (g_ext_call != nullptr) {
                const std::string* text = nullptr;
                if (const auto* item = ext_pending_at(value);
                    item != nullptr && item->kind == ExtPending::Kind::String) {
                    text = &item->text;
                } else if (const auto found = g_ext_call->strings.find(value);
                           found != g_ext_call->strings.end()) {
                    text = &found->second;
                }
                if (text == nullptr)
                    return -1;
                *data = text->c_str();
                if (len != nullptr)
                    *len = text->size();
                return 0;
            }
            if (!AURA_IS_STRING(value) || AURA_STRING_SPACE(value) != 0)
                return -1;
            const auto index = static_cast<std::size_t>(AURA_STRING_SLOT(value));
            // Issue #6165: return stable, NUL-terminated backing storage directly
            // (zero copy, no shared TLS buffer) so multiple views stay valid together.
            if (current_ext_string_mode() == 1) {
                std::size_t text_len = 0;
                const char* text = aura_jit_pool_string_len(index, &text_len);
                if (text == nullptr)
                    return -1;
                contract_assert(text[text_len] == '\0');
                *data = text;
                if (len != nullptr)
                    *len = text_len;
                return 0;
            }
            if (ext_host_strings() == nullptr || index >= ext_host_strings()->size())
                return -1;
            const std::string_view sv = (*ext_host_strings())[index].view();
            contract_assert(sv.data() != nullptr);
            contract_assert(sv.data()[sv.size()] == '\0');
            *data = sv.data();
            if (len != nullptr)
                *len = sv.size();
            return 0;
        } catch (const std::exception&) {
            return -1;
        }
    }

    extern "C" aura_v aura_ext_host_make_error(const char* message) {
        try {
            if (g_ext_no_host)
                return AURA_V_VOID;
            if (g_ext_call != nullptr) {
                ExtPending item;
                item.kind = ExtPending::Kind::Error;
                item.text = message != nullptr ? message : "extension error";
                return ext_defer(std::move(item));
            }
            return ext_host_error(message);
        } catch (const std::exception&) {
            return AURA_V_VOID;
        }
    }

    // ── Issue #5841: roots for values an extension makes in one call ──
    // The interpreter heaps are reclaimed by marks that can start on another
    // scheduler thread, so a string or vector the extension made and has not
    // yet put into a container would be reachable only from its C stack.
    // Each call that makes a heap value opens one codec_inflight_roots frame
    // (the registry the reclaims already consult, #5294) and every such value
    // is pushed to it until the call returns. --jit lists are JIT pairs; they
    // are rooted through the pair-root stack (#5518) instead.
    constexpr std::size_t kExtRootBatch = 256;
    struct ExtCallRoots {
        std::optional<::aura::compiler::codec_inflight_roots::ScopedFrame> frame;
        // Values not yet in the registry. While the frame is open the
        // automatic reclaims defer (codec_inflight_roots::active()), so the
        // buffer is flushed in batches and before every container mint.
        // Empty (no allocation) for calls that make no heap values.
        std::vector<std::int64_t> pending;
        std::vector<std::int64_t> jit_pairs;
        ::aura::compiler::gc_roots::RootSpan jit_pairs_root{};
        int string_mode = 0;
    };
    thread_local ExtCallRoots* t_ext_roots = nullptr;
    extern "C" void** aura_ext_current_roots_slot() noexcept __attribute__((weak));
    ExtCallRoots* current_ext_roots() noexcept {
        if (aura_ext_current_roots_slot != nullptr) {
            if (void** slot = aura_ext_current_roots_slot(); slot != nullptr)
                return static_cast<ExtCallRoots*>(*slot);
        }
        return t_ext_roots;
    }
    void set_current_ext_roots(ExtCallRoots* roots) noexcept {
        if (aura_ext_current_roots_slot != nullptr) {
            if (void** slot = aura_ext_current_roots_slot(); slot != nullptr) {
                *slot = roots;
                return;
            }
        }
        t_ext_roots = roots;
    }
    [[nodiscard]] int current_ext_string_mode() noexcept {
        if (const auto* roots = current_ext_roots(); roots != nullptr)
            return roots->string_mode;
        return 0;
    }
    void ext_flush_roots(ExtCallRoots& roots);
} // namespace
extern "C" void aura_pair_roots_push(const std::int64_t* slots, std::uint32_t count)
    __attribute__((weak));
extern "C" void aura_pair_roots_pop() __attribute__((weak));
extern "C" std::int64_t aura_alloc_pair(std::int64_t car, std::int64_t cdr) __attribute__((weak));
namespace {
    // RAII: installs a root set for one extension call (or one BLOCKING
    // result materialization) on this thread.
    class ExtCallRootScope {
    public:
        explicit ExtCallRootScope(int string_mode = 0)
            : previous_(current_ext_roots()) {
            roots_.string_mode = string_mode;
            set_current_ext_roots(&roots_);
        }
        ~ExtCallRootScope() {
            // Flush pending roots into the frame before it closes so an
            // exception/nested return never drops them in a half-open
            // registry state, then restore the enclosing call's roots.
            ext_flush_roots(roots_);
            roots_.jit_pairs_root.reset();
            set_current_ext_roots(previous_);
        }
        ExtCallRootScope(const ExtCallRootScope&) = delete;
        ExtCallRootScope& operator=(const ExtCallRootScope&) = delete;
        ExtCallRootScope(ExtCallRootScope&&) = delete;
        ExtCallRootScope& operator=(ExtCallRootScope&&) = delete;

    private:
        ExtCallRoots roots_;
        ExtCallRoots* previous_;
    };

    void ext_flush_roots(ExtCallRoots& roots) {
        if (roots.frame && !roots.pending.empty()) {
            ::aura::compiler::codec_inflight_roots::push_many(
                roots.frame->id(), roots.pending.data(), roots.pending.size());
        }
        roots.pending.clear();
    }

    void ext_ensure_roots_frame() {
        auto* roots = current_ext_roots();
        if (roots != nullptr && !roots->frame)
            roots->frame.emplace(::aura::compiler::codec_inflight_roots::FrameRooting::Deferred);
    }

    void ext_keep_eval(aura_v value) {
        auto* roots = current_ext_roots();
        if (roots == nullptr || AURA_IS_FIXNUM(value))
            return;
        if (!roots->frame)
            roots->frame.emplace();
        if (roots->pending.empty())
            roots->pending.reserve(kExtRootBatch);
        roots->pending.push_back(static_cast<std::int64_t>(value));
        if (roots->pending.size() == kExtRootBatch)
            ext_flush_roots(*roots);
    }

    // Issue #6135: jit_pairs is rooted via RAII RootSpan::rebind (no manual push/pop).
    void ext_keep_jit_pair(std::int64_t value) {
        auto* roots = current_ext_roots();
        if (roots == nullptr)
            return;
        roots->jit_pairs.push_back(value);
        roots->jit_pairs_root.rebind(roots->jit_pairs.data(), roots->jit_pairs.size());
    }

    aura_v ext_make_container_now(const aura_v* items, std::size_t len, bool as_list) {
        if (items == nullptr && len != 0)
            return ext_host_error(as_list ? "make_list: null items" : "make_vector: null items");
        if (len > std::numeric_limits<std::uint32_t>::max())
            return ext_host_error(as_list ? "make_list: too long" : "make_vector: too long");
        if (as_list && current_ext_string_mode() == 1 && aura_alloc_pair != nullptr) {
            // --jit: the program's lists are JIT pairs (aura_jit_list).
            // Issue #6135: RAII RootSpan + Rooted<int64_t> replace manual push/pop.
            const ::aura::compiler::gc_roots::RootSpan items_root(items, len);
            ::aura::compiler::gc_roots::Rooted<std::int64_t> tail(AURA_V_VOID);
            bool failed = false;
            for (std::size_t i = len; i-- > 0;) {
                const std::int64_t pair = aura_alloc_pair(items[i], tail.get());
                if (pair == AURA_V_VOID) {
                    failed = true;
                    break;
                }
                tail.set(pair);
            }
            if (failed)
                return ext_host_error("make_list: out of memory");
            const std::int64_t result = tail.get();
            if (result != AURA_V_VOID)
                ext_keep_jit_pair(result);
            return static_cast<aura_v>(result);
        }
        if (ext_host_runtime() == nullptr || !ext_host_runtime()->has_ext_container())
            return ext_host_error(as_list ? "make_list: no evaluator"
                                          : "make_vector: no evaluator");
        ext_ensure_roots_frame();
        // Small rows (the common case) stay on the stack.
        constexpr std::size_t kInline = 32;
        std::array<types::EvalValue, kInline> inline_values{};
        std::vector<types::EvalValue> heap_values;
        if (len > kInline)
            heap_values.resize(len);
        const std::span<types::EvalValue> values =
            len > kInline ? std::span<types::EvalValue>(heap_values)
                          : std::span<types::EvalValue>(inline_values.data(), len);
        for (std::size_t i = 0; i < len; ++i) {
            aura_v word = items[i];
            // --jit: make_string returned a JIT-pool string; evaluator
            // containers hold evaluator-heap strings (the PrimCall bridge,
            // convert_str_for_eval, does the same for JIT-built vectors).
            if (current_ext_string_mode() == 1 && AURA_IS_STRING(word) &&
                AURA_STRING_SPACE(word) == 0 && ext_host_strings() != nullptr) {
                std::size_t text_len = 0;
                const char* text = aura_jit_pool_string_len(
                    static_cast<std::size_t>(AURA_STRING_SLOT(word)), &text_len);
                if (text != nullptr) {
                    word = types::make_string(ext_host_strings()->mint(std::string(text, text_len)))
                               .val;
                    ext_keep_eval(word);
                }
            }
            values[i] = types::EvalValue{static_cast<std::int64_t>(word)};
        }
        if (auto* roots = current_ext_roots(); roots != nullptr)
            ext_flush_roots(*roots); // the items are in the registry before the mint
        const aura_v out = ext_host_runtime()->ext_container(values, as_list).val;
        ext_keep_eval(out);
        return out;
    }

    aura_v ext_make_container(const aura_v* items, std::size_t len, bool as_list) {
        try {
            if (g_ext_no_host)
                return AURA_V_VOID;
            if (g_ext_call != nullptr) {
                if (items == nullptr && len != 0)
                    return ext_host_error(as_list ? "make_list: null items"
                                                  : "make_vector: null items");
                ExtPending item;
                item.kind = as_list ? ExtPending::Kind::List : ExtPending::Kind::Vector;
                item.items.assign(items, items + len);
                return ext_defer(std::move(item));
            }
            return ext_make_container_now(items, len, as_list);
        } catch (const std::bad_alloc&) {
            return ext_host_error("make_vector: out of memory");
        } catch (const std::exception&) {
            return ext_host_error("make_vector: failed");
        }
    }

    extern "C" aura_v aura_ext_host_make_vector(const aura_v* items, std::size_t len) {
        return ext_make_container(items, len, false);
    }

    extern "C" aura_v aura_ext_host_make_list(const aura_v* items, std::size_t len) {
        return ext_make_container(items, len, true);
    }

    // Issue #5856: nrows lists of ncols values (cells row major), in a list.
    // The evaluator path mints every pair under one lock hold; a BLOCKING
    // pool thread, --jit, or a bare runtime builds the same shape from
    // make_list calls.
    extern "C" aura_v aura_ext_host_make_rows(const aura_v* cells, std::size_t nrows,
                                              std::size_t ncols) {
        try {
            if (g_ext_no_host)
                return AURA_V_VOID;
            if (nrows != 0 && ncols != 0 && cells == nullptr)
                return ext_host_error("make_rows: null cells");
            if (ncols != 0 && nrows > std::numeric_limits<std::uint32_t>::max() / ncols)
                return ext_host_error("make_rows: too many cells");
            if (nrows == 0)
                return AURA_V_VOID;
            const bool fast = g_ext_call == nullptr && current_ext_string_mode() != 1 &&
                              ncols != 0 && ext_host_runtime() != nullptr &&
                              ext_host_runtime()->has_ext_rows();
            if (!fast) {
                std::vector<aura_v> heads(nrows);
                for (std::size_t r = 0; r < nrows; ++r) {
                    heads[r] =
                        ext_make_container(ncols != 0 ? cells + r * ncols : nullptr, ncols, true);
                    if (heads[r] == AURA_V_VOID && ncols != 0)
                        return AURA_V_VOID;
                }
                return ext_make_container(heads.data(), nrows, true);
            }
            const std::size_t n = nrows * ncols;
            std::vector<types::EvalValue> values(n);
            for (std::size_t i = 0; i < n; ++i)
                values[i] = types::EvalValue{static_cast<std::int64_t>(cells[i])};
            ext_ensure_roots_frame();
            if (auto* roots = current_ext_roots(); roots != nullptr)
                ext_flush_roots(*roots); // the cells are in the registry before the mint
            const aura_v out = ext_host_runtime()->ext_rows(values, ncols).val;
            ext_keep_eval(out);
            return out;
        } catch (const std::bad_alloc&) {
            return ext_host_error("make_rows: out of memory");
        } catch (const std::exception&) {
            return ext_host_error("make_rows: failed");
        }
    }

    // ── Issue #5842: first-class bytes ──────────────────────────────
    // make_bytes used to return a fixnum index into a process blob table
    // (unreadable from Aura, never freed). It now mints the same owner +
    // U8 view pair as std/bytes (evaluator_primitives_bytes.cpp), so the
    // value is bytes? in Aura and the GC finalizes its block.
    constexpr std::string_view kExtBytesTag = "aura:bytes";

    struct ExtExternalBytes {
        void (*release)(void* cookie) = nullptr;
        void* cookie = nullptr;
    };

    extern "C" void aura_ext_external_bytes_release(void* record) {
        const std::unique_ptr<ExtExternalBytes> owned{static_cast<ExtExternalBytes*>(record)};
        if (owned && owned->release != nullptr)
            owned->release(owned->cookie);
    }

    // Owner slot for data (finalized as fin(fin_arg or data)) plus its
    // full view. Returns AURA_V_VOID when no evaluator heap is installed.
    aura_v ext_mint_bytes(void* data, std::size_t len, void* fin, void* fin_arg) {
        if (ext_host_runtime() == nullptr || ext_host_opaques() == nullptr || data == nullptr)
            return AURA_V_VOID;
        std::unique_lock<std::recursive_mutex> lk;
        if (auto* mu = ext_host_runtime()->opaque_alloc_mutex(); mu != nullptr)
            lk = std::unique_lock<std::recursive_mutex>(*mu);
        auto& heap = *ext_host_opaques();
        auto mint = [&heap](void* p) {
            auto packed = ext_host_runtime()->mint_opaque_slot(heap, p);
            if (packed == ~std::uint64_t{0}) {
                const auto slot = static_cast<std::uint32_t>(heap.size());
                heap.push_back(p);
                packed = types::pack_opaque_index(slot, 0);
            }
            // Issue #3022 / #3291: the slot addresses native memory.
            aura::core::lifetime::note_ffi_opaque_create_exempt("external-native-addr");
            return packed;
        };
        const auto owner = mint(data);
        const auto owner_slot = types::opaque_slot_index(owner);
        ext_host_runtime()->add_native_handle(owner_slot, fin, std::string(kExtBytesTag), fin_arg);
        const auto view = mint(data);
        ext_host_runtime()->add_native_view(
            types::opaque_slot_index(view),
            FFIRuntime::NativeView{owner_slot, 0, len, FFIRuntime::ViewKind::U8,
                                   types::opaque_generation_of(owner)});
        return types::make_opaque(view).val;
    }

    aura_v ext_make_bytes_now(const std::uint8_t* bytes, std::size_t len) {
        ext_ensure_roots_frame();
        // Issue #5856: malloc, not calloc — every byte is overwritten below
        // (a zero-length block holds no readable byte).
        auto* block = static_cast<unsigned char*>(std::malloc(len == 0 ? 1 : len));
        if (block == nullptr)
            return ext_host_error("make_bytes: out of memory");
        if (bytes != nullptr && len != 0)
            std::memcpy(block, bytes, len);
        const aura_v out =
            ext_mint_bytes(block, len, void_from_fn(&aura_bytes_block_free), nullptr);
        if (out == AURA_V_VOID)
            std::free(block);
        else
            ext_keep_eval(out); // Issue #5841
        return out;
    }

    extern "C" aura_v aura_ext_host_make_bytes(const std::uint8_t* bytes, std::size_t len) {
        try {
            if (g_ext_no_host)
                return AURA_V_VOID;
            if (bytes == nullptr && len != 0)
                return ext_host_error("make_bytes: null data");
            if (g_ext_call != nullptr) {
                ExtPending item;
                item.kind = ExtPending::Kind::Bytes;
                item.text.assign(reinterpret_cast<const char*>(bytes), bytes != nullptr ? len : 0);
                return ext_defer(std::move(item));
            }
            return ext_make_bytes_now(bytes, len);
        } catch (const std::exception&) {
            return ext_host_error("make_bytes: failed");
        }
    }

    // Zero-copy: Aura reads data in place and calls release(cookie) once,
    // when the value becomes unreachable (or the process tears down the
    // evaluator's heap). release is also called when the call fails.
    extern "C" aura_v aura_ext_host_make_external_bytes(const std::uint8_t* data, std::size_t len,
                                                        void (*release)(void* cookie),
                                                        void* cookie) {
        auto drop = [release, cookie]() {
            if (release != nullptr)
                release(cookie);
        };
        try {
            if (g_ext_no_host) {
                drop();
                return AURA_V_VOID;
            }
            if (data == nullptr) {
                drop();
                return len == 0 ? aura_ext_host_make_bytes(nullptr, 0)
                                : ext_host_error("make_external_bytes: null data");
            }
            if (g_ext_call != nullptr) {
                ExtPending item;
                item.kind = ExtPending::Kind::ExternalBytes;
                item.ptr = const_cast<std::uint8_t*>(data);
                item.len = len;
                item.finalizer = release;
                item.cookie = cookie;
                const aura_v word = ext_defer(std::move(item));
                if (word == AURA_V_VOID)
                    drop();
                return word;
            }
            ext_ensure_roots_frame();
            auto record = std::make_unique<ExtExternalBytes>();
            record->release = release;
            record->cookie = cookie;
            const aura_v out =
                ext_mint_bytes(const_cast<std::uint8_t*>(data), len,
                               void_from_fn(&aura_ext_external_bytes_release), record.get());
            if (out == AURA_V_VOID) {
                drop();
                return out;
            }
            (void)record.release(); // the owner slot's finalizer frees it
            ext_keep_eval(out);     // Issue #5841
            return out;
        } catch (const std::exception&) {
            drop();
            return ext_host_error("make_external_bytes: failed");
        }
    }

    // Issue #5856: every bytes cell of one make_rows_typed call shares one
    // owner block (one malloc, one handle, one finalizer); each value is a U8
    // view at its offset, as std/bytes slices are (a reachable view keeps the
    // owner). Returns false when no evaluator heap is installed.
    bool ext_mint_bytes_batch(const aura_cell* cells, std::span<const std::size_t> at,
                              std::span<types::EvalValue> out) {
        if (ext_host_runtime() == nullptr || ext_host_opaques() == nullptr)
            return false;
        std::size_t total = 0;
        for (const auto i : at)
            total += cells[i].len;
        auto* block = static_cast<unsigned char*>(std::malloc(total == 0 ? 1 : total));
        if (block == nullptr)
            return false;
        std::unique_lock<std::recursive_mutex> lk;
        if (auto* mu = ext_host_runtime()->opaque_alloc_mutex(); mu != nullptr)
            lk = std::unique_lock<std::recursive_mutex>(*mu);
        auto& heap = *ext_host_opaques();
        // Issue #5856: one generation-vector sync for owner + every view slot.
        ext_host_runtime()->prepare_opaque_slots(heap.size() + at.size() + 1);
        auto mint = [&heap](void* p) {
            auto packed = ext_host_runtime()->mint_opaque_slot_presized(heap, p);
            if (packed == ~std::uint64_t{0}) {
                const auto slot = static_cast<std::uint32_t>(heap.size());
                heap.push_back(p);
                packed = types::pack_opaque_index(slot, 0);
            }
            aura::core::lifetime::note_ffi_opaque_create_exempt("external-native-addr");
            return packed;
        };
        const auto owner = mint(block);
        const auto owner_slot = types::opaque_slot_index(owner);
        const auto gen = types::opaque_generation_of(owner);
        ext_host_runtime()->add_native_handle(owner_slot, void_from_fn(&aura_bytes_block_free),
                                              std::string(kExtBytesTag), nullptr);
        std::size_t off = 0;
        for (std::size_t k = 0; k < at.size(); ++k) {
            const aura_cell& c = cells[at[k]];
            if (c.len != 0)
                std::memcpy(block + off, c.u.p, c.len);
            const auto view = mint(block + off);
            ext_host_runtime()->add_native_view(
                types::opaque_slot_index(view),
                FFIRuntime::NativeView{owner_slot, off, c.len, FFIRuntime::ViewKind::U8, gen});
            out[k] = types::make_opaque(view);
            off += c.len;
        }
        return true;
    }

    // Issue #5856: one cell as a plain aura_v through the make_* entry points
    // (the BLOCKING / --jit / bare-runtime path of make_rows_typed).
    aura_v ext_cell_value(const aura_cell& c) {
        switch (c.kind) {
            case AURA_CELL_VALUE:
                return c.u.v;
            case AURA_CELL_INT:
                return aura_ext_host_make_int(c.u.i);
            case AURA_CELL_FLOAT:
                return aura_ext_host_make_float(c.u.f);
            case AURA_CELL_STRING:
                return aura_ext_host_make_string(static_cast<const char*>(c.u.p), c.len);
            case AURA_CELL_BYTES:
                return aura_ext_host_make_bytes(static_cast<const std::uint8_t*>(c.u.p), c.len);
            case AURA_CELL_FLOATS: {
                std::vector<aura_v> items(c.len);
                const auto* d = static_cast<const double*>(c.u.p);
                for (std::uint32_t i = 0; i < c.len; ++i)
                    items[i] = aura_ext_host_make_float(d[i]);
                return aura_ext_host_make_vector(items.data(), items.size());
            }
            default:
                return ext_host_error("make_rows_typed: unknown cell kind");
        }
    }

    extern "C" aura_v aura_ext_host_make_rows_typed(const aura_cell* cells, std::size_t nrows,
                                                    std::size_t ncols) {
        try {
            if (g_ext_no_host)
                return AURA_V_VOID;
            if (nrows != 0 && ncols != 0 && cells == nullptr)
                return ext_host_error("make_rows_typed: null cells");
            if (ncols != 0 && nrows > std::numeric_limits<std::uint32_t>::max() / ncols)
                return ext_host_error("make_rows_typed: too many cells");
            if (nrows == 0)
                return AURA_V_VOID;
            const std::size_t n = nrows * ncols;
            const bool fast = g_ext_call == nullptr && current_ext_string_mode() != 1 &&
                              ncols != 0 && ext_host_runtime() != nullptr &&
                              ext_host_runtime()->has_ext_rows_typed();
            if (!fast) {
                // BLOCKING / --jit / bare-runtime path: one validation pass,
                // then the per-cell conversion used by make_rows.
                for (std::size_t i = 0; i < n; ++i) {
                    const auto& c = cells[i];
                    switch (c.kind) {
                        case AURA_CELL_VALUE:
                        case AURA_CELL_INT:
                        case AURA_CELL_FLOAT:
                            break;
                        case AURA_CELL_STRING:
                        case AURA_CELL_BYTES:
                        case AURA_CELL_FLOATS:
                            if (c.len != 0 && c.u.p == nullptr)
                                return ext_host_error("make_rows_typed: null data");
                            break;
                        default:
                            return ext_host_error("make_rows_typed: unknown cell kind");
                    }
                }
                std::vector<aura_v> values(n);
                for (std::size_t i = 0; i < n; ++i) {
                    values[i] = ext_cell_value(cells[i]);
                    if (values[i] == AURA_V_VOID && cells[i].kind != AURA_CELL_VALUE)
                        return AURA_V_VOID;
                }
                return aura_ext_host_make_rows(values.data(), nrows, ncols);
            }
            // Issue #5856 stage 11: one fused pass validates and fills. The
            // old path walked every cell twice (count, then fill); for a
            // 10k x 8 row batch that is 80k extra switch iterations.
            ext_ensure_roots_frame();
            std::vector<types::EvalValue> values(n);
            std::vector<double> floats;
            std::vector<std::size_t> float_at; // cell index, or n + item index
            std::vector<std::size_t> bytes_at;
            std::vector<FFIRuntime::ExtTypedString> strs;
            std::vector<FFIRuntime::ExtTypedVector> vecs;
            std::vector<types::EvalValue> items; // vector items, pre-minted floats
            // index / items base / item count, resolved to spans after items
            // no longer grows.
            std::vector<std::array<std::size_t, 3>> vec_desc;
            floats.reserve(n);
            float_at.reserve(n);
            bytes_at.reserve(n / 8 + 1);
            strs.reserve(n / 4 + 1);
            vec_desc.reserve(n / 8 + 1);
            for (std::size_t i = 0; i < n; ++i) {
                const auto& c = cells[i];
                switch (c.kind) {
                    case AURA_CELL_VALUE:
                        values[i] = types::EvalValue{static_cast<std::int64_t>(c.u.v)};
                        break;
                    case AURA_CELL_INT:
                        if (c.u.i > AURA_FIXNUM_MAX || c.u.i < AURA_FIXNUM_MIN) {
                            floats.push_back(static_cast<double>(c.u.i));
                            float_at.push_back(i);
                        } else {
                            values[i] = types::EvalValue{
                                static_cast<std::int64_t>(static_cast<std::uint64_t>(c.u.i) << 1)};
                        }
                        break;
                    case AURA_CELL_FLOAT:
                        floats.push_back(c.u.f);
                        float_at.push_back(i);
                        break;
                    case AURA_CELL_STRING:
                        if (c.len != 0 && c.u.p == nullptr)
                            return ext_host_error("make_rows_typed: null data");
                        strs.push_back(
                            {i, std::string_view(static_cast<const char*>(c.u.p), c.len)});
                        break;
                    case AURA_CELL_BYTES:
                        if (c.len != 0 && c.u.p == nullptr)
                            return ext_host_error("make_rows_typed: null data");
                        bytes_at.push_back(i);
                        break;
                    case AURA_CELL_FLOATS: {
                        if (c.len != 0 && c.u.p == nullptr)
                            return ext_host_error("make_rows_typed: null data");
                        const auto* d = static_cast<const double*>(c.u.p);
                        const std::size_t base = items.size();
                        for (std::uint32_t k = 0; k < c.len; ++k) {
                            floats.push_back(d[k]);
                            float_at.push_back(n + base + k);
                            items.push_back(types::make_void());
                        }
                        vec_desc.push_back({i, base, c.len});
                        break;
                    }
                    default:
                        return ext_host_error("make_rows_typed: unknown cell kind");
                }
            }
            if (!floats.empty()) {
                const auto boxed = std::make_unique_for_overwrite<std::int64_t[]>(floats.size());
                aura_alloc_floats(floats.data(), floats.size(), boxed.get());
                for (std::size_t k = 0; k < floats.size(); ++k) {
                    const auto at = float_at[k];
                    (at < n ? values[at] : items[at - n]) = types::EvalValue{boxed[k]};
                }
            }
            vecs.reserve(vec_desc.size());
            for (const auto& d : vec_desc)
                vecs.push_back(
                    {d[0], std::span<const types::EvalValue>(items.data() + d[1], d[2])});
            if (!bytes_at.empty()) {
                std::vector<types::EvalValue> minted(bytes_at.size());
                if (!ext_mint_bytes_batch(cells, bytes_at, minted))
                    return ext_host_error("make_rows_typed: bytes mint failed");
                for (std::size_t k = 0; k < bytes_at.size(); ++k) {
                    values[bytes_at[k]] = minted[k];
                    ext_keep_eval(minted[k].val); // Issue #5841: rooted like make_bytes
                }
            }
            if (auto* roots = current_ext_roots(); roots != nullptr)
                ext_flush_roots(*roots);
            const aura_v out =
                ext_host_runtime()->ext_rows_typed(values, strs, vecs, ncols, floats.size()).val;
            ext_keep_eval(out);
            return out;
        } catch (const std::bad_alloc&) {
            return ext_host_error("make_rows_typed: out of memory");
        } catch (const std::exception&) {
            return ext_host_error("make_rows_typed: failed");
        }
    }

    // Live first-class bytes -> (data, len). Caller does not hold the lock.
    bool ext_resolve_bytes(aura_v value, const std::uint8_t*& data, std::size_t& len) {
        if (ext_host_runtime() == nullptr || ext_host_opaques() == nullptr)
            return false;
        const types::EvalValue boxed{value};
        if (!types::is_opaque(boxed))
            return false;
        std::unique_lock<std::recursive_mutex> lk;
        if (auto* mu = ext_host_runtime()->opaque_alloc_mutex(); mu != nullptr)
            lk = std::unique_lock<std::recursive_mutex>(*mu);
        char* base = nullptr;
        FFIRuntime::NativeView view;
        if (!ext_host_runtime()->resolve_native_view(*ext_host_opaques(),
                                                     types::as_opaque_idx(boxed), base, view) ||
            view.kind != FFIRuntime::ViewKind::U8)
            return false;
        void* owner_ptr = nullptr;
        const auto owner_packed =
            types::pack_opaque_index(static_cast<std::uint32_t>(view.owner), view.owner_gen);
        if (!ext_host_runtime()->live_tagged_handle(*ext_host_opaques(), owner_packed, kExtBytesTag,
                                                    owner_ptr))
            return false;
        data = reinterpret_cast<const std::uint8_t*>(base);
        len = view.count;
        return true;
    }

    // Issue #5842: f64 / f32 vectors are first-class bytes holding the
    // elements in native order (one representation in the interpreter,
    // --jit and AOT-C; read them with bytes-ref 'f64le / 'f32le). No host
    // blob table.
    extern "C" aura_v aura_ext_host_make_f64(const double* data, std::size_t len) {
        if (len > SIZE_MAX / sizeof(double))
            return AURA_V_VOID;
        return aura_ext_host_make_bytes(reinterpret_cast<const std::uint8_t*>(data),
                                        len * sizeof(double));
    }

    extern "C" aura_v aura_ext_host_make_f32(const float* data, std::size_t len) {
        if (len > SIZE_MAX / sizeof(float))
            return AURA_V_VOID;
        return aura_ext_host_make_bytes(reinterpret_cast<const std::uint8_t*>(data),
                                        len * sizeof(float));
    }

    extern "C" int aura_ext_host_bytes_view(aura_v value, aura_bytes_view* out) {
        void* raw = nullptr;
        std::size_t count = 0;
        if (out == nullptr)
            return -1;
        *out = aura_bytes_view{};
        if (AURA_IS_STRING(value)) {
            const char* text = nullptr;
            std::size_t len = 0;
            if (aura_ext_host_string_data(value, &text, &len) != 0)
                return -1;
            out->data = reinterpret_cast<const std::uint8_t*>(text);
            out->len = len;
            return 0;
        }
        // Issue #5842: only first-class bytes (and strings, above). A plain
        // fixnum used to be dereferenced as a blob index.
        (void)raw;
        (void)count;
        if (g_ext_no_host)
            return -1;
        if (g_ext_call != nullptr) {
            if (const auto* item = ext_pending_at(value); item != nullptr) {
                if (item->kind == ExtPending::Kind::Bytes) {
                    out->data = reinterpret_cast<const std::uint8_t*>(item->text.data());
                    out->len = item->text.size();
                    return 0;
                }
                if (item->kind == ExtPending::Kind::ExternalBytes) {
                    out->data = static_cast<const std::uint8_t*>(item->ptr);
                    out->len = item->len;
                    return 0;
                }
                return -1;
            }
            const auto found = g_ext_call->bytes.find(value);
            if (found == g_ext_call->bytes.end())
                return -1;
            out->data = reinterpret_cast<const std::uint8_t*>(found->second.data());
            out->len = found->second.size();
            return 0;
        }
        const std::uint8_t* data = nullptr;
        std::size_t len = 0;
        if (!ext_resolve_bytes(value, data, len))
            return -1;
        out->data = data;
        out->len = len;
        return 0;
    }

    // A typed view of bytes (or a string): the length must be a whole
    // number of elements and the data aligned for the element type.
    template <typename T> int ext_typed_view(aura_v value, const T*& data, std::size_t& len) {
        aura_bytes_view bytes{};
        if (aura_ext_host_bytes_view(value, &bytes) != 0)
            return -1;
        if (bytes.len % sizeof(T) != 0 ||
            reinterpret_cast<std::uintptr_t>(bytes.data) % alignof(T) != 0)
            return -1;
        data = reinterpret_cast<const T*>(bytes.data);
        len = bytes.len / sizeof(T);
        return 0;
    }

    extern "C" int aura_ext_host_f64_view(aura_v value, aura_f64_view* out) {
        if (out == nullptr)
            return -1;
        *out = aura_f64_view{};
        return ext_typed_view(value, out->data, out->len);
    }

    extern "C" int aura_ext_host_f32_view(aura_v value, aura_f32_view* out) {
        if (out == nullptr)
            return -1;
        *out = aura_f32_view{};
        return ext_typed_view(value, out->data, out->len);
    }

    extern "C" aura_v aura_ext_host_make_handle(void* ptr, void (*finalizer)(void*)) {
        try {
            if (g_ext_no_host)
                return AURA_V_VOID;
            if (g_ext_call != nullptr && ptr != nullptr) {
                ExtPending item;
                item.kind = ExtPending::Kind::Handle;
                item.ptr = ptr;
                item.finalizer = finalizer;
                return ext_defer(std::move(item));
            }
            if (ptr == nullptr || ext_host_runtime() == nullptr || ext_host_opaques() == nullptr)
                return ext_host_error("make_handle: null");
            ext_ensure_roots_frame();
            // Same lock as ext_mint_bytes: a scheduler worker resolving a
            // BLOCKING result can run beside GC/opaque sweeps and other
            // workers; heap growth and add_native_handle need exclusion.
            std::unique_lock<std::recursive_mutex> lock;
            if (auto* mu = ext_host_runtime()->opaque_alloc_mutex(); mu != nullptr)
                lock = std::unique_lock<std::recursive_mutex>(*mu);
            auto& heap = *ext_host_opaques();
            auto packed = ext_host_runtime()->mint_opaque_slot(heap, ptr);
            if (packed == ~std::uint64_t{0}) {
                const auto slot = static_cast<std::uint32_t>(heap.size());
                heap.push_back(ptr);
                ext_host_runtime()->note_appended_opaque(heap);
                packed = types::pack_opaque_index(slot, 0);
            }
            aura::core::lifetime::note_ffi_opaque_create_exempt("external-native-addr");
            ext_host_runtime()->add_native_handle(types::opaque_slot_index(packed),
                                                  void_from_fn(finalizer), "ext");
            const aura_v out = types::make_opaque(packed).val;
            // Issue #5950: a handle resolved from a BLOCKING pending result
            // must stay rooted until the caller stores it; otherwise a GC
            // sweep on a sibling scheduler worker finalizes the native
            // object (e.g. ORT Embedder) while it is still in use.
            ext_keep_eval(out);
            return out;
        } catch (const std::exception&) {
            return ext_host_error("make_handle: failed");
        }
    }

    extern "C" int aura_ext_host_handle_ptr(aura_v value, void** out) {
        if (out == nullptr || g_ext_no_host)
            return -1;
        if (g_ext_call != nullptr) {
            if (const auto* item = ext_pending_at(value);
                item != nullptr && item->kind == ExtPending::Kind::Handle) {
                *out = item->ptr;
                return 0;
            }
            const auto found = g_ext_call->handles.find(value);
            if (found == g_ext_call->handles.end())
                return -1;
            *out = found->second;
            return 0;
        }
        if (ext_host_runtime() == nullptr || ext_host_opaques() == nullptr)
            return -1;
        const types::EvalValue boxed{value};
        if (!types::is_opaque(boxed))
            return -1;
        std::unique_lock<std::recursive_mutex> lock;
        if (auto* mu = ext_host_runtime()->opaque_alloc_mutex(); mu != nullptr)
            lock = std::unique_lock<std::recursive_mutex>(*mu);
        std::uint32_t slot = 0;
        if (!ext_host_runtime()->locate_opaque(*ext_host_opaques(), types::as_opaque_idx(boxed),
                                               slot))
            return -1;
        *out = (*ext_host_opaques())[slot];
        return 0;
    }

    using ExtOffloadPark = int (*)(void (*run)(void*), void* ctx, int cancellable);
    std::atomic<ExtOffloadPark> g_ext_offload_park{nullptr};

    // Issue #5702: FdWaitStatus as int (serve/scheduler.h): 0 ready,
    // 1 timeout, 2 cancelled, anything else an error.
    extern "C" int aura_io_wait_fd(int fd, std::uint32_t want_events, int timeout_ms) noexcept
        __attribute__((weak));
    // src/compiler/evaluator_primitives_messaging.cpp; weak like the above.
    extern "C" int aura_fiber_cancel_take_current() noexcept __attribute__((weak));

    extern "C" int aura_ext_host_wait_fd(int fd, std::uint32_t events, std::int64_t timeout_ms) {
        constexpr std::uint32_t kKnown = AURA_EXT_FD_READ | AURA_EXT_FD_WRITE;
        if (fd < 0 || events == 0 || (events & ~kKnown) != 0)
            return AURA_EXT_EINVAL;
        // Off the fiber (a BLOCKING body or an offload fn) a plain poll only
        // holds a pool thread.
        if (g_ext_call != nullptr || g_ext_no_host || aura_io_wait_fd == nullptr)
            return aura_ext_wait_fd_poll(fd, events, timeout_ms);
        std::uint32_t mask = 0;
        if ((events & AURA_EXT_FD_READ) != 0)
            mask |= EPOLLIN;
        if ((events & AURA_EXT_FD_WRITE) != 0)
            mask |= EPOLLOUT;
        const int wait_ms =
            timeout_ms < 0 ? -1 : static_cast<int>(std::min<std::int64_t>(timeout_ms, 3'600'000));
        switch (aura_io_wait_fd(fd, mask, wait_ms)) {
            case 0:
                return AURA_EXT_OK;
            case 1:
                return AURA_EXT_ETIMEDOUT;
            case 2:
                // Like wait-fd (#5716): the call that sees the cancel takes it,
                // so the fiber can still send its result.
                if (aura_fiber_cancel_take_current != nullptr)
                    (void)aura_fiber_cancel_take_current();
                return AURA_EXT_ECANCELED;
            default:
                return AURA_EXT_EIO;
        }
    }

    struct ExtOffloadRequest {
        void (*fn)(void*) = nullptr;
        void* arg = nullptr;
    };

    void ext_offload_request_run(void* ctx) {
        const std::unique_ptr<ExtOffloadRequest> request(static_cast<ExtOffloadRequest*>(ctx));
        const bool previous = g_ext_no_host;
        g_ext_no_host = true;
        request->fn(request->arg);
        g_ext_no_host = previous;
    }

    // Not cancellable: fn and arg belong to the extension, so the fiber
    // waits for fn to return even when fiber:cancel arrives.
    extern "C" int aura_ext_host_offload(void (*fn)(void* arg), void* arg) {
        if (fn == nullptr)
            return AURA_EXT_EINVAL;
        const ExtOffloadPark park = g_ext_offload_park.load(std::memory_order_acquire);
        if (park == nullptr || g_ext_call != nullptr || g_ext_no_host) {
            fn(arg);
            return AURA_EXT_OK;
        }
        auto* request = new (std::nothrow) ExtOffloadRequest{fn, arg};
        if (request == nullptr) {
            fn(arg);
            return AURA_EXT_OK;
        }
        if (park(&ext_offload_request_run, request, 0) < 0) {
            delete request;
            fn(arg);
        }
        return AURA_EXT_OK;
    }

    void install_ext_host(FFIRuntime* runtime, ::aura::compiler::LockedStringHeap* strings,
                          std::vector<void*>* opaques) {
        {
            std::scoped_lock lock(g_ext_host_registry_mu);
            g_ext_host_registry[static_cast<const void*>(strings)] =
                ExtHostBinding{runtime, strings, opaques};
            g_ext_host_registry_gen.fetch_add(1, std::memory_order_release);
        }
        aura_host_api api{};
        api.size = static_cast<std::uint32_t>(sizeof api);
        api.abi = AURA_EXT_ABI;
        api.value_abi = AURA_VALUE_ABI;
        api.make_int = aura_ext_host_make_int;
        api.as_int = aura_ext_host_as_int;
        api.make_float = aura_ext_host_make_float;
        api.as_float = aura_ext_host_as_float;
        api.make_string = aura_ext_host_make_string;
        api.string_data = aura_ext_host_string_data;
        api.make_bytes = aura_ext_host_make_bytes;
        api.bytes_view = aura_ext_host_bytes_view;
        api.make_f64_vector = aura_ext_host_make_f64;
        api.f64_view = aura_ext_host_f64_view;
        api.make_f32_vector = aura_ext_host_make_f32;
        api.f32_view = aura_ext_host_f32_view;
        api.make_error = aura_ext_host_make_error;
        api.make_handle = aura_ext_host_make_handle;
        api.handle_ptr = aura_ext_host_handle_ptr;
        api.wait_fd = aura_ext_host_wait_fd;
        api.offload = aura_ext_host_offload;
        api.make_external_bytes = aura_ext_host_make_external_bytes;
        api.make_vector = aura_ext_host_make_vector;
        api.make_list = aura_ext_host_make_list;
        api.make_rows = aura_ext_host_make_rows;
        api.make_rows_typed = aura_ext_host_make_rows_typed;
        aura_ext_set_host(&api);
    }
} // namespace

// Global C symbol. The JIT file only has a weak declaration, so this
// definition must not sit in the anonymous namespace.
extern "C" int aura_ext_invoke(void* fn, const std::int64_t* args, std::size_t nargs, int mode,
                               std::int64_t* out, char* err, std::size_t err_cap) {
    std::int64_t dummy = 0;
    const std::int64_t* argv = args != nullptr ? args : &dummy;
    if (out == nullptr || fn == nullptr) {
        if (err != nullptr && err_cap > 0)
            std::snprintf(err, err_cap, "error: extension call is missing");
        return -1;
    }
    const ExtHostCallScope host_scope;
    // Issue #5841 / #6164: values and string_mode stay rooted on the fiber until return.
    const ExtCallRootScope roots(mode);
    try {
        using Tagged = std::int64_t (*)(const std::int64_t*, std::size_t);
        *out = fn_from_void<Tagged>(fn)(argv, nargs);
        return 0;
    } catch (const std::exception&) {
        if (err != nullptr && err_cap > 0)
            std::snprintf(err, err_cap, "error: extension raised an exception");
        return -1;
    } catch (...) {
        // [SILENCE-PRIM-#615] extern "C" must not throw; record the failure.
        if (err != nullptr && err_cap > 0)
            std::snprintf(err, err_cap, "error: extension raised an exception");
        return -1;
    }
}

namespace {
    // Issue #5702: one BLOCKING call. phase: 0 running, 1 finished,
    // 2 abandoned by a cancelled waiter (the pool thread then drops it).
    struct ExtBlockingCall {
        void* fn = nullptr;
        ExtHostBinding host_binding;
        std::vector<std::int64_t> args;
        ExtOffloadCall call;
        std::int64_t raw = 0;
        int rc = 0;
        std::array<char, ::aura::scale::kTwoHundredFiftySix> err{};
        std::atomic<int> phase{0};
    };

    // Calling thread, before the call: copy what the host would read from
    // evaluator heaps for each argument word.
    void ext_snapshot_args(ExtOffloadCall& call, const std::int64_t* args, std::size_t nargs) {
        for (std::size_t index = 0; index < nargs; ++index) {
            const std::int64_t word = args[index];
            if (AURA_IS_STRING(word)) {
                const char* text = nullptr;
                std::size_t len = 0;
                if (aura_ext_host_string_data(word, &text, &len) == 0)
                    call.strings.emplace(word, std::string(text, len));
            } else if (AURA_IS_FLOAT(word)) {
                double number = 0.0;
                if (aura_ext_host_as_float(word, &number) == 0)
                    call.floats.emplace(word, number);
            } else if (!AURA_IS_FIXNUM(word)) {
                // Issue #5842: a bytes argument is copied like a string.
                const std::uint8_t* data = nullptr;
                std::size_t len = 0;
                if (ext_resolve_bytes(word, data, len))
                    call.bytes.emplace(word, std::string(reinterpret_cast<const char*>(data), len));
                void* ptr = nullptr;
                if (aura_ext_host_handle_ptr(word, &ptr) == 0)
                    call.handles.emplace(word, ptr);
            }
        }
    }

    // Run every finalizer of a handle the caller will never see.
    void ext_finalize_unresolved(ExtOffloadCall& call) noexcept {
        for (auto& item : call.pending) {
            if (item.kind == ExtPending::Kind::Handle && !item.resolved &&
                item.finalizer != nullptr) {
                item.resolved = true;
                item.finalizer(item.ptr);
            }
            if (item.kind == ExtPending::Kind::ExternalBytes && !item.resolved) {
                item.resolved = true;
                if (item.finalizer != nullptr)
                    item.finalizer(item.cookie);
            }
        }
    }

    // Calling thread, after the call: mint the real value of a pending word.
    std::int64_t ext_resolve(ExtOffloadCall& call, std::int64_t word) {
        if ((word & ::aura::scale::kMaskFF) != kExtPendingLow8)
            return word;
        const auto index = static_cast<std::size_t>(AURA_IMM_PAYLOAD(word));
        if (index >= call.pending.size())
            return AURA_V_VOID;
        auto& item = call.pending[index];
        item.resolved = true;
        switch (item.kind) {
            case ExtPending::Kind::String:
                return aura_ext_host_make_string(item.text.data(), item.text.size());
            case ExtPending::Kind::Float:
                return aura_ext_host_make_float(item.number);
            case ExtPending::Kind::Error:
                return aura_ext_host_make_error(item.text.c_str());
            case ExtPending::Kind::Handle:
                return aura_ext_host_make_handle(item.ptr, item.finalizer);
            case ExtPending::Kind::Bytes:
                return ext_make_bytes_now(reinterpret_cast<const std::uint8_t*>(item.text.data()),
                                          item.text.size());
            case ExtPending::Kind::ExternalBytes:
                return aura_ext_host_make_external_bytes(static_cast<const std::uint8_t*>(item.ptr),
                                                         item.len, item.finalizer, item.cookie);
            case ExtPending::Kind::Vector:
            case ExtPending::Kind::List: {
                // Issue #5841: placeholders inside become real values first.
                // Copy: resolving an item can grow call.pending.
                const std::vector<aura_v> words = item.items;
                const bool as_list = item.kind == ExtPending::Kind::List;
                std::vector<aura_v> real(words.size());
                for (std::size_t i = 0; i < words.size(); ++i)
                    real[i] =
                        static_cast<aura_v>(ext_resolve(call, static_cast<std::int64_t>(words[i])));
                return ext_make_container_now(real.data(), real.size(), as_list);
            }
        }
        return AURA_V_VOID;
    }

    void ext_blocking_run(void* ctx) {
        std::shared_ptr<ExtBlockingCall> state;
        {
            const std::unique_ptr<std::shared_ptr<ExtBlockingCall>> holder(
                static_cast<std::shared_ptr<ExtBlockingCall>*>(ctx));
            state = std::move(*holder);
        }
        ExtOffloadCall* const previous = g_ext_call;
        g_ext_call = &state->call;
        {
            const ExtHostBindingScope worker_host_scope(state->host_binding);
            state->rc = aura_ext_invoke(state->fn, state->args.data(), state->args.size(), 0,
                                        &state->raw, state->err.data(), state->err.size());
        }
        g_ext_call = previous;
        int expected = 0;
        if (!state->phase.compare_exchange_strong(expected, 1, std::memory_order_acq_rel))
            ext_finalize_unresolved(state->call); // abandoned: nobody resolves
    }

    // Bind-time marshaller for c-func rows whose signature names U64 / I64.
    // The row is registered with the aura_ext tagged-word convention, so
    // apply_closure hands the arguments to aura_ext_invoke unchanged and returns
    // the tagged word the thunk produces. apply_closure and the eval_flat_*
    // functions therefore keep their base source and base code generation.
    // One thunk per binding slot: the thunk receives only the argument words,
    // so the slot index (a template constant) is how it finds its binding.
    namespace wide_ffi {
        struct WideFfiBinding {
            void* fn = nullptr;
            FFIRuntime* runtime = nullptr;
            int ret_type = 1;
            std::vector<int> arg_types;
            std::string name;
        };
        inline constexpr std::size_t kWideFfiCap = 1024;
        std::array<WideFfiBinding, kWideFfiCap> g_wide_bindings;
        std::mutex g_wide_mu;
        std::size_t g_wide_count = 0;

        const char* wide_kind_name(int kind) {
            switch (kind) {
                case 2:
                    return "Float";
                case 3:
                    return "String";
                case 4:
                    return "Opaque";
                case 5:
                    return "Handle";
                case 6:
                    return "U64";
                case 7:
                    return "I64";
                default:
                    return "Int";
            }
        }

        bool parse_wide_text(std::string_view text, bool uns, std::uint64_t& bits) {
            if (text.empty())
                return false;
            bool neg = false;
            if (text.front() == '+' || text.front() == '-') {
                neg = text.front() == '-';
                text.remove_prefix(1);
            }
            int base = 10;
            if (text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
                base = 16;
                text.remove_prefix(2);
            }
            if (text.empty())
                return false;
            std::uint64_t value = 0;
            const auto [ptr, ec] =
                std::from_chars(text.data(), text.data() + text.size(), value, base);
            if (ec != std::errc{} || ptr != text.data() + text.size())
                return false;
            if (neg) {
                if (uns && base == 10)
                    return false;
                value = std::uint64_t{0} - value;
            }
            bits = value;
            return true;
        }

        bool wide_bits(aura_v word, bool uns, std::uint64_t& bits) {
            const types::EvalValue arg{word};
            if (types::is_int(arg)) {
                const std::int64_t value = types::as_int(arg);
                if (uns && value < 0)
                    return false;
                bits = static_cast<std::uint64_t>(value);
                return true;
            }
            const char* text = nullptr;
            std::size_t len = 0;
            if (aura_ext_host_string_data(word, &text, &len) != 0 || text == nullptr)
                return false;
            return parse_wide_text(std::string_view(text, len), uns, bits);
        }

        aura_v wide_error(const std::string& message) {
            return aura_ext_host_make_error(message.c_str());
        }

        std::int64_t wide_dispatch(std::size_t slot, const std::int64_t* argv, std::size_t nargs) {
            const WideFfiBinding& binding = g_wide_bindings.at(slot);
            const auto& arg_types = binding.arg_types;
            if (nargs != arg_types.size())
                return wide_error("c-func " + binding.name + ": arity mismatch");
            std::array<std::int64_t, pure::kFfiMaxIntSlots> ic{};
            std::array<double, pure::kFfiMaxSseSlots> dc{};
            int ni = 0;
            int nd = 0;
            for (std::size_t i = 0; i < nargs; ++i) {
                const int atype = arg_types[i];
                const aura_v word = argv != nullptr ? argv[i] : 0;
                const types::EvalValue arg{word};
                const std::string where =
                    "c-func " + binding.name + ": argument " + std::to_string(i) + " is not a ";
                if (atype == 2) {
                    double number = 0.0;
                    if (types::is_float(arg))
                        number = types::as_float(arg);
                    else if (types::is_int(arg))
                        number = static_cast<double>(types::as_int(arg));
                    else
                        return wide_error(where + "Float");
                    dc[static_cast<std::size_t>(nd++)] = number;
                    continue;
                }
                std::int64_t passed = 0;
                if (atype == 3) {
                    const char* text = nullptr;
                    std::size_t len = 0;
                    if (aura_ext_host_string_data(word, &text, &len) != 0 || text == nullptr)
                        return wide_error(where + "String");
                    passed = reinterpret_cast<std::int64_t>(text);
                } else if (atype == 4) {
                    if (types::is_opaque(arg)) {
                        const auto packed = types::as_opaque_idx(arg);
                        const auto index = types::opaque_slot_index(packed);
                        const auto gen = types::opaque_generation_of(packed);
                        auto* heap = ext_host_opaques();
                        const auto gens = binding.runtime != nullptr
                                              ? binding.runtime->opaque_generations()
                                              : std::span<const std::uint32_t>{};
                        if (heap != nullptr && !gens.empty() && index < heap->size() &&
                            (index >= gens.size() || gens[index] != gen))
                            return wide_error("c-func " + binding.name + ": argument " +
                                              std::to_string(i) + " is a stale Opaque");
                        passed = heap != nullptr && index < heap->size()
                                     ? reinterpret_cast<std::int64_t>((*heap)[index])
                                     : 0;
                    } else if (types::is_int(arg)) {
                        passed = types::as_int(arg);
                    } else {
                        return wide_error(where + "Opaque");
                    }
                } else if (atype == 6 || atype == 7) {
                    std::uint64_t bits = 0;
                    if (!wide_bits(word, atype == 6, bits))
                        return wide_error(where + wide_kind_name(atype));
                    passed = static_cast<std::int64_t>(bits);
                } else if (atype == 5) {
                    return wide_error("c-func " + binding.name +
                                      ": Handle arguments cannot be combined with U64 / I64");
                } else {
                    if (!types::is_int(arg))
                        return wide_error(where + "Int");
                    passed = types::as_int(arg);
                }
                ic[static_cast<std::size_t>(ni++)] = passed;
            }
            if (binding.ret_type == 2) {
                const double result =
                    pure::ffi_call_by_class<double>(binding.fn, ic.data(), dc.data(), ni, nd);
                return aura_ext_host_make_float(result);
            }
            const std::int64_t result =
                pure::ffi_call_by_class<std::int64_t>(binding.fn, ic.data(), dc.data(), ni, nd);
            if (binding.ret_type == 3 && result != 0) {
                const char* text =
                    reinterpret_cast<const char*>(static_cast<std::uintptr_t>(result));
                const std::string_view view(text != nullptr ? text : "");
                return aura_ext_host_make_string(view.data(), view.size());
            }
            if (binding.ret_type == 4) {
                auto* heap = ext_host_opaques();
                if (heap == nullptr || binding.runtime == nullptr)
                    return wide_error("c-func " + binding.name +
                                      ": Opaque result needs a host heap");
                void* raw = reinterpret_cast<void*>(static_cast<std::uintptr_t>(result));
                const std::uint64_t packed = binding.runtime->mint_opaque_slot(*heap, raw);
                return types::make_opaque(packed).val;
            }
            if (binding.ret_type == 6) {
                const auto wide = static_cast<std::uint64_t>(result);
                if (wide <=
                    static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max() >> 1))
                    return types::make_int(static_cast<std::int64_t>(wide)).val;
                const std::string text = std::to_string(wide);
                return aura_ext_host_make_string(text.data(), text.size());
            }
            if (binding.ret_type == 7) {
                if (types::fits_fixnum(result))
                    return types::make_int(result).val;
                const std::string text = std::to_string(result);
                return aura_ext_host_make_string(text.data(), text.size());
            }
            return types::make_int_or_promote(result).val;
        }

        template <std::size_t I>
        std::int64_t wide_thunk(const std::int64_t* argv, std::size_t nargs) {
            return wide_dispatch(I, argv, nargs);
        }
        template <std::size_t... I>
        constexpr std::array<void*, sizeof...(I)> wide_thunk_table(std::index_sequence<I...>) {
            return {reinterpret_cast<void*>(&wide_thunk<I>)...};
        }
        const std::array<void*, kWideFfiCap> g_wide_thunks =
            wide_thunk_table(std::make_index_sequence<kWideFfiCap>{});

        // Returns the thunk for a new binding, or nullptr when the table is full.
        void* bind_wide_ffi(void* fn, FFIRuntime* runtime, int ret_type,
                            const std::vector<int>& arg_types, const std::string& name) {
            std::scoped_lock lock(g_wide_mu);
            if (g_wide_count >= kWideFfiCap)
                return nullptr;
            const std::size_t slot = g_wide_count++;
            auto& binding = g_wide_bindings[slot];
            binding.fn = fn;
            binding.runtime = runtime;
            binding.ret_type = ret_type;
            binding.arg_types = arg_types;
            binding.name = name;
            return g_wide_thunks[slot];
        }

        bool signature_has_wide(int ret_type, const std::vector<int>& arg_types) {
            if (ret_type == 6 || ret_type == 7)
                return true;
            for (const int atype : arg_types)
                if (atype == 6 || atype == 7)
                    return true;
            return false;
        }
    } // namespace wide_ffi

    int ext_invoke_inline(void* fn, const std::int64_t* args, std::size_t nargs, std::int64_t* out,
                          char* err, std::size_t err_cap) {
        return aura_ext_invoke(fn, args, nargs, 0, out, err, err_cap) == 0 ? 0 : -1;
    }
} // namespace

extern "C" void aura_ext_set_offload_park(int (*park)(void (*run)(void*), void* ctx,
                                                      int cancellable)) {
    g_ext_offload_park.store(park, std::memory_order_release);
}

extern "C" int aura_ext_invoke_blocking(void* fn, const std::int64_t* args, std::size_t nargs,
                                        std::int64_t* out, char* err, std::size_t err_cap) {
    const ExtHostBinding host_binding = ext_host_resolve_binding();
    const ExtHostBindingScope host_scope(host_binding);
    const ExtOffloadPark park = g_ext_offload_park.load(std::memory_order_acquire);
    if (park == nullptr || g_ext_call != nullptr || g_ext_no_host || out == nullptr)
        return ext_invoke_inline(fn, args, nargs, out, err, err_cap);
    std::shared_ptr<ExtBlockingCall> state;
    std::shared_ptr<ExtBlockingCall>* holder = nullptr;
    try {
        state = std::make_shared<ExtBlockingCall>();
        state->fn = fn;
        state->host_binding = host_binding;
        if (args != nullptr)
            state->args.assign(args, args + nargs);
        ext_snapshot_args(state->call, state->args.data(), state->args.size());
        holder = new std::shared_ptr<ExtBlockingCall>(state);
    } catch (const std::exception&) {
        return ext_invoke_inline(fn, args, nargs, out, err, err_cap);
    }
    const int parked = park(&ext_blocking_run, holder, 1);
    if (parked < 0) {
        delete holder;
        return ext_invoke_inline(fn, args, nargs, out, err, err_cap);
    }
    if (parked == 1) {
        int expected = 0;
        if (state->phase.compare_exchange_strong(expected, 2, std::memory_order_acq_rel))
            return 1;
        // The call finished while the cancel was observed: keep its result.
    }
    (void)state->phase.load(std::memory_order_acquire);
    if (state->rc != 0) {
        if (err != nullptr && err_cap > 0)
            std::snprintf(err, err_cap, "%s", state->err.data());
        ext_finalize_unresolved(state->call);
        return -1;
    }
    {
        const ExtCallRootScope roots; // Issue #5841
        *out = ext_resolve(state->call, state->raw);
    }
    ext_finalize_unresolved(state->call);
    return 0;
}

static void ffi_emit_load_audit(bool allowed, std::string_view path) {
    using ::aura::core::security_event::SecurityEventKind;
    using ::aura::core::security_event_wal::emit_security_event_durable;
    const auto epoch = ::aura::core::current_mutation_epoch();
    const auto aid = ::aura::core::agent_security::current_agent_id();
    const std::string reason = std::format("ffi-native-outside-sandbox agent={} lib={}",
                                           static_cast<unsigned long long>(aid), path);
    emit_security_event_durable(allowed ? SecurityEventKind::EffectAllow
                                        : SecurityEventKind::EffectDeny,
                                0, epoch, epoch, 0, "ffi:load", reason.c_str(), !allowed,
                                static_cast<std::int64_t>(aura_fiber_current_id()));
}
// Issue #5033: c-load / c-func — library and symbol resolution.
void FFIRuntime::register_library_primitives(
    RegisterFn add, ::aura::compiler::LockedStringHeap* sh, std::vector<void*>* oh,
    std::array<std::uint64_t, ::aura::scale::kBits16>* coverage_counters) {
    install_ext_host(this, sh, oh);
    add("c-load", [this, sh, coverage_counters](std::span<const EvalValue> a) -> EvalValue {
        FfiRenderHotpathGuard hp;
        if (coverage_counters)
            (*coverage_counters)[8]++;
        if (a.empty() || !types::is_string(a[0]))
            return make_int(0);
        std::string path = (*sh)[types::as_string_idx(a[0])];
        if (!aura::compiler::security::lib_in_ffi_scope(path)) {
            ffi_emit_load_audit(false, path);
            std::println(std::cerr, "c-load: library not granted: {}", path);
            return make_int(0);
        }
        if (aura::memory::is_prod_preset_active()) {
            const auto aid = aura::core::agent_security::current_agent_id();
            const bool approved =
                aura::core::agent_security::consume_approval("ffi:load", path, aid, 0) ||
                aura::core::agent_security::consume_approval("c-load", path, aid, 0);
            if (!approved) {
                ffi_emit_load_audit(false, path);
                std::println(std::cerr, "c-load: approval-required for ffi:load target={} agent={}",
                             path, aid);
                return make_int(0);
            }
        }
        void* lib = ::dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!lib) {
            auto err = ::dlerror();
            auto msg = err ? std::string(err) : "dlopen failed";
            std::println(std::cerr, "c-load: {}", msg);
            return make_int(0);
        }
        ffi_emit_load_audit(true, path);
        std::scoped_lock lock(ffi_table_mu_);
        auto idx = libs_.size();
        libs_.push_back(lib);
        return make_int(static_cast<std::int64_t>(idx));
    });

    add("c-func", [this, sh, coverage_counters](const auto& a) -> EvalValue {
        FfiRenderHotpathGuard hp;
        if (coverage_counters)
            (*coverage_counters)[8]++;
        // (c-func lib-id "name" sig-string)
        // lib-id -1 uses RTLD_DEFAULT
        // Issue #979: diagnostics to stderr — bare println defaults to
        // stdout and pollutes --serve JSON protocol stream.
        if (a.size() < 3 || !types::is_int(a[0]) || !types::is_string(a[1])) {
            std::println(std::cerr, "c-func: expected (c-func lib-id \"name\" signature");
            std::println(std::cerr,
                         "  signature format: \"(ArgType) -> RetType\"  e.g. \"(String) -> Int\"");
            return make_int(0);
        }
        auto raw_lib_id = types::as_int(a[0]);
        void* lib = RTLD_DEFAULT;
        if (raw_lib_id >= 0) {
            auto lib_idx = static_cast<std::size_t>(raw_lib_id);
            {
                std::scoped_lock lock(ffi_table_mu_);
                if (lib_idx >= libs_.size()) {
                    std::println(std::cerr,
                                 "c-func: invalid library handle {} (use -1 for RTLD_DEFAULT)",
                                 lib_idx);
                    return make_int(0);
                }
                lib = libs_[lib_idx];
            }
        }
        std::string name = (*sh)[types::as_string_idx(a[1])];
        int ret_type = 1;
        std::vector<int> arg_types;
        std::vector<std::string> handle_tags;
        std::string sig_text = "() -> Void";
        if (types::is_string(a[2])) {
            std::string sig = (*sh)[types::as_string_idx(a[2])];
            sig_text = sig;
            std::string sig_err;
            if (!parse_ffi_sig(sig, ret_type, arg_types, &sig_err, &handle_tags)) {
                std::println(std::cerr, "c-func: invalid signature '{}'", sig);
                std::println(std::cerr, "  reason: {}", sig_err);
                std::println(std::cerr, "  expected: \"(ArgType) -> RetType\"");
                std::println(std::cerr,
                             "  valid types: Int, Float, String, Opaque, Handle:<tag>, Void");
                return make_int(0);
            }
        } else if (types::is_int(a[2])) {
            ret_type = static_cast<int>(types::as_int(a[2]));
            for (std::size_t i = 3; i < a.size(); ++i)
                if (types::is_int(a[i]))
                    arg_types.push_back(static_cast<int>(types::as_int(a[i])));
            sig_text = "(Int) -> Int";
        } else {
            std::println(std::cerr,
                         "c-func: third arg must be signature string like \"(String) -> Int\"");
            return make_int(0);
        }
        // Issue #4553: reject a signature the call path cannot pass. The
        // old marshaler accepted any arity and silently dropped arguments
        // past the 6th; apply_closure now passes up to 16 integer-class
        // (Int / String / Opaque / Handle:tag) and 8 Float slots
        // (evaluator_pure.ixx pure::kFfiMaxIntSlots / pure::kFfiMaxSseSlots). Void is
        // only valid as the whole argument list ("(Void) -> Int" is a
        // nullary function). Kind 5 counts as integer-class.
        if (arg_types.size() == 1 && arg_types[0] == 0) {
            arg_types.clear();
            handle_tags.clear();
        }
        {
            std::size_t n_int = 0, n_sse = 0;
            bool void_arg = false;
            for (int at : arg_types) {
                if (at == 0)
                    void_arg = true;
                else if (at == 2)
                    ++n_sse;
                else
                    ++n_int;
            }
            if (void_arg || n_int > kFfiSigMaxIntSlots || n_sse > kFfiSigMaxSseSlots) {
                std::println(std::cerr, "c-func: unsupported signature for '{}'", name);
                if (void_arg)
                    std::println(std::cerr, "  reason: Void is not an argument type");
                else
                    std::println(std::cerr,
                                 "  reason: {} integer-class and {} Float arguments; at most {} "
                                 "integer-class (Int, String, Opaque, Handle:tag) and {} Float are "
                                 "supported",
                                 n_int, n_sse, kFfiSigMaxIntSlots, kFfiSigMaxSseSlots);
                return make_int(0);
            }
        }
        auto* fn_ptr = ::dlsym(lib, name.c_str());
        if (!fn_ptr) {
            auto* err = ::dlerror();
            std::println(std::cerr, "c-func: symbol '{}' not found in library", name);
            if (err)
                std::println(std::cerr, "  dlerror: {}", err);
            std::println(std::cerr,
                         "  tip: use (c-func -1 \"{}\" \"(String) -> Int\") with RTLD_DEFAULT",
                         name);
            return make_int(0);
        }
        FFIFunc rec;
        rec.fn_ptr = fn_ptr;
        rec.name = name;
        rec.ret_type = ret_type;
        rec.arg_types = std::move(arg_types);
        rec.arg_handle_tags = std::move(handle_tags);
        if (wide_ffi::signature_has_wide(rec.ret_type, rec.arg_types)) {
            // U64 / I64 rows call through a bind-time thunk on the tagged-word
            // convention; apply_closure itself is unchanged.
            void* thunk =
                wide_ffi::bind_wide_ffi(fn_ptr, this, rec.ret_type, rec.arg_types, rec.name);
            if (thunk == nullptr) {
                std::println(std::cerr, "c-func: too many U64 / I64 signatures");
                return make_int(0);
            }
            rec.fn_ptr = thunk;
            rec.convention = 1;
            rec.ret_type = 8;
            rec.ext_nargs = static_cast<std::uint32_t>(rec.arg_types.size());
        }
        const auto fidx = push_recorded_func(std::move(rec), sh);
        if (fidx == std::numeric_limits<std::uint64_t>::max())
            return make_int(0);
        // Issue #5699: the same table records the c-func. A second registration
        // of the same C symbol stays legal and does not fail this call.
        aura_ext_note_cfunc(name.c_str(), sig_text.c_str(), fn_ptr);
        // Issue #4532: FFI ids carry their own namespace bit. The old
        // (1ULL << 63) tag died in the closure payload's pool shift — the
        // raw index then collided with TW closure ids in apply_closure.
        auto closure_id = types::make_ffi_closure_id(fidx);
        return types::make_closure(closure_id);
    });

    auto ext_fail = [this](std::string message) -> EvalValue {
        if (opaque_raise_)
            return opaque_raise_(std::move(message));
        std::println(std::cerr, "{}", message);
        return make_int(0);
    };

    // Issue #5699: (ext:load path package) → image handle | error.
    add("ext:load", [this, sh, ext_fail](std::span<const EvalValue> a) -> EvalValue {
        if (a.size() < 2 || !types::is_string(a[0]) || !types::is_string(a[1]))
            return ext_fail("error: ext:load expected (ext:load path package)");
        const auto& path = (*sh)[types::as_string_idx(a[0])];
        if (!aura::compiler::security::lib_in_ffi_scope(path)) {
            ffi_emit_load_audit(false, path);
            return ext_fail("error: extension library not granted");
        }
        if (aura::memory::is_prod_preset_active()) {
            const auto aid = aura::core::agent_security::current_agent_id();
            const bool approved =
                aura::core::agent_security::consume_approval("ffi:load", path, aid, 0) ||
                aura::core::agent_security::consume_approval("ext:load", path, aid, 0);
            if (!approved) {
                ffi_emit_load_audit(false, path);
                return ext_fail("error: approval-required for ffi:load target=" +
                                std::string(path));
            }
        }
        const auto& owner = (*sh)[types::as_string_idx(a[1])];
        char err[256];
        err[0] = '\0';
        const int image = aura_ext_load(path.c_str(), owner.c_str(), err, sizeof err);
        if (image <= 0)
            return ext_fail(err[0] != '\0' ? std::string(err)
                                           : std::string("error: extension load failed"));
        ffi_emit_load_audit(true, path);
        return make_int(image);
    });

    // (ext:func image "symbol") → tagged FFI closure | error.
    add("ext:func", [this, sh, ext_fail](std::span<const EvalValue> a) -> EvalValue {
        if (a.size() < 2 || !types::is_int(a[0]) || !types::is_string(a[1]))
            return ext_fail("error: ext:func expected (ext:func image name)");
        aura_ext_sym sym{};
        const auto image = static_cast<int>(types::as_int(a[0]));
        const std::string symbol = (*sh)[types::as_string_idx(a[1])];
        if (aura_ext_lookup(image, symbol.c_str(), &sym) == 0 || sym.fn == nullptr) {
            return ext_fail("error: primitive \"" + symbol + "\" is not registered");
        }
        if (sym.nargs > 32u)
            return ext_fail("error: extension arity is too large");
        FFIFunc rec;
        rec.fn_ptr = sym.fn;
        rec.name = sym.name;
        rec.ret_type = 8;
        rec.convention = 1;
        rec.effects = sym.effects;
        rec.flags = sym.flags;
        rec.ext_nargs = sym.nargs;
        const auto index = push_recorded_func(std::move(rec), sh);
        return types::make_closure(types::make_ffi_closure_id(index));
    });

    add("ext:registered?", [sh](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty() || !types::is_string(a[0]))
            return make_bool(false);
        const auto& symbol = (*sh)[types::as_string_idx(a[0])];
        return make_bool(aura_ext_is_registered(symbol.c_str()) != 0);
    });
}

EvalValue FFIRuntime::bundled_ext_func(const std::string& lib_path, const std::string& owner,
                                       const std::string& name,
                                       ::aura::compiler::LockedStringHeap* string_heap) {
    const auto fail = [this](std::string message) -> EvalValue {
        if (opaque_raise_)
            return opaque_raise_(std::move(message));
        std::println(std::cerr, "{}", message);
        return make_void();
    };
    int image = aura_ext_image_of(owner.c_str());
    if (image <= 0) {
        char err[256];
        err[0] = '\0';
        image = aura_ext_load(lib_path.c_str(), owner.c_str(), err, sizeof err);
        if (image <= 0)
            return fail(err[0] != '\0' ? std::string(err)
                                       : std::string("error: extension load failed"));
    }
    aura_ext_sym sym{};
    if (aura_ext_lookup(image, name.c_str(), &sym) == 0 || sym.fn == nullptr)
        return fail("error: primitive \"" + name + "\" is not registered");
    FFIFunc rec;
    rec.fn_ptr = sym.fn;
    rec.name = sym.name;
    rec.ret_type = 8;
    rec.convention = 1;
    rec.effects = sym.effects;
    rec.flags = sym.flags;
    rec.ext_nargs = sym.nargs;
    const auto index = push_recorded_func(std::move(rec), string_heap);
    if (index == std::numeric_limits<std::uint64_t>::max())
        return fail("error: out of memory");
    return types::make_closure(types::make_ffi_closure_id(index));
}

std::uint64_t FFIRuntime::push_recorded_func(FFIFunc rec,
                                             ::aura::compiler::LockedStringHeap* string_heap) {
    // Issue #6184: single-flight registration under ffi_table_mu_. The row is
    // fully constructed before func_count_ is release-published, and readers
    // load block pointers / count with acquire, so a concurrent first call
    // never observes an unbound or torn row (the "cannot call: value" race).
    std::scoped_lock lock(ffi_table_mu_);
    const std::size_t index = func_count_.load(std::memory_order_relaxed);
    const std::size_t block_index = index / kFfiFuncBlockSize;
    if (block_index >= kFfiFuncBlockCount)
        return std::numeric_limits<std::uint64_t>::max();
    const auto block_it = func_blocks_.begin() + static_cast<std::ptrdiff_t>(block_index);
    FfiFuncBlock* rows = block_it->load(std::memory_order_relaxed);
    if (rows == nullptr) {
        auto owned = std::make_unique<FfiFuncBlock>();
        rows = owned.get();
        owned_blocks_.push_back(std::move(owned));
        block_it->store(rows, std::memory_order_release);
    }
    const std::size_t slot = index % kFfiFuncBlockSize;
    auto row_it = rows->items.begin() + static_cast<std::ptrdiff_t>(slot);
    *row_it = std::move(rec);
    func_count_.store(index + 1, std::memory_order_release);
    // Issue #5702: a BLOCKING aura_ext row stays off the JIT fast slot, so
    // the JIT reaches it through apply_closure and the offload path.
    const FFIFunc& saved = *row_it;
    const bool blocking = saved.convention == 1 && (saved.flags & AURA_EXT_BLOCKING) != 0;
    if (aura_jit_register_ffi_fast_desc != nullptr && !blocking) {
        const int* arg_types = saved.arg_types.empty() ? nullptr : saved.arg_types.data();
        const std::size_t nargs = saved.convention == 1 ? static_cast<std::size_t>(saved.ext_nargs)
                                                        : saved.arg_types.size();
        aura_jit_register_ffi_fast_desc(static_cast<const void*>(string_heap),
                                        static_cast<std::uint64_t>(index), saved.fn_ptr,
                                        saved.ret_type, arg_types, nargs);
    }
    return static_cast<std::uint64_t>(index);
}

// Issue #5033: c-opaque* / c-alloc / c-free plus the opaque-stats probe.
void FFIRuntime::register_opaque_primitives(
    RegisterFn add, ::aura::compiler::LockedStringHeap* sh, std::vector<void*>* oh,
    std::array<std::uint64_t, ::aura::scale::kBits16>* coverage_counters) {
    add("c-opaque", [this, oh, coverage_counters](std::span<const EvalValue> a) -> EvalValue {
        FfiRenderHotpathGuard hp;
        if (coverage_counters)
            (*coverage_counters)[8]++;
        if (a.empty() || !types::is_int(a[0]))
            return make_int(0);
        auto addr = types::as_int(a[0]);
        void* p = aura::compiler::ptr_from_i64(addr);
        // Issue #4556: polling the same address reuses its slot (the slot
        // is valid while it still holds p — c-free / densify rewrite break
        // the match) instead of growing opaque_heap_ by one per call.
        if (auto reuse = reuse_opaque_alias(oh, p))
            return types::make_opaque(*reuse);
        auto packed = mint_opaque_slot(*oh, p);
        if (packed == ~std::uint64_t{0}) {
            const auto slot = static_cast<std::uint32_t>(oh->size());
            oh->push_back(p);
            note_appended_opaque(*oh);
            packed = types::pack_opaque_index(slot, 0);
        }
        if (p != nullptr)
            opaque_alias_slot_[p] = packed;
        // Issue #3022 / #3057: GENERAL_OBJECT_PIN_EXEMPT: external-native-addr
        // Not an arena create. Densify-tracked aliases in opaque_heap_
        // are slot-covered at known-root walk (#3057).
        aura::core::lifetime::note_ffi_opaque_create_exempt("external-native-addr");
        return types::make_opaque(packed);
    });

    add("c-opaque?", [this](std::span<const EvalValue> a) -> EvalValue {
        FfiRenderHotpathGuard hp;
        return types::make_bool(!a.empty() && types::is_opaque(a[0]));
    });

    add("c-opaque->int", [this, oh](std::span<const EvalValue> a) -> EvalValue {
        FfiRenderHotpathGuard hp;
        if (a.empty() || !types::is_opaque(a[0]))
            return make_int(0);
        const auto packed = types::as_opaque_idx(a[0]);
        // An index past the heap is not a recycled slot (unit tests and a
        // cleared heap). A generation mismatch must not return the new
        // tenant's pointer.
        if (types::opaque_slot_index(packed) >= oh->size())
            return make_int(0);
        std::uint32_t slot = 0;
        if (!locate_opaque(*oh, packed, slot))
            return raise_stale_opaque("c-opaque->int: stale opaque (the slot was recycled)");
        return make_int(aura::compiler::i64_from_ptr((*oh)[slot]));
    });

    add("c-alloc", [this, oh, coverage_counters](std::span<const EvalValue> a) -> EvalValue {
        FfiRenderHotpathGuard hp;
        if (coverage_counters)
            (*coverage_counters)[8]++;
        if (a.empty() || !types::is_int(a[0]))
            return make_int(0);
        auto size = static_cast<std::size_t>(types::as_int(a[0]));
        if (size == 0)
            return make_int(0);
        auto* ptr = ::aura::core::c_calloc(1, size);
        aura::perf_obs::record_alloc(aura::perf_obs::AllocType::Bytes, size);
        // Issue #980: track allocation size for bounds checks. Record it
        // before the slot is published.
        opaque_sizes_[ptr] = size;
        auto packed = mint_opaque_slot(*oh, ptr);
        if (packed == ~std::uint64_t{0}) {
            const auto slot = static_cast<std::uint32_t>(oh->size());
            oh->push_back(ptr);
            note_appended_opaque(*oh);
            packed = types::pack_opaque_index(slot, 0);
        }
        // Issue #3022 / #3057: GENERAL_OBJECT_PIN_EXEMPT: libc-heap
        // calloc is not densify-tracked. Survive densify as-is.
        aura::core::lifetime::note_ffi_opaque_create_exempt("libc-heap");
        return types::make_opaque(packed);
    });

    add("c-free", [this, oh](std::span<const EvalValue> a) -> EvalValue {
        FfiRenderHotpathGuard hp;
        if (a.empty() || !types::is_opaque(a[0]))
            return make_void();
        const auto packed = types::as_opaque_idx(a[0]);
        // Past the heap: nothing to free. A generation mismatch is a stale
        // value — do not free, take, or count a double-free of the new tenant.
        if (types::opaque_slot_index(packed) >= oh->size())
            return make_void();
        std::uint32_t slot = 0;
        if (!locate_opaque(*oh, packed, slot))
            return make_void();
        void* ptr = (*oh)[slot];
        // Issue #1230: double-free of a still-generation-matching null slot.
        // A recycled slot's second c-free misses above (generation bump).
        if (ptr == nullptr) {
            ++double_free_total_;
            return make_void();
        }
        // Issue #4556: c-free of a handle closes it (finalizer once, no
        // libc free of a foreign pointer); c-free of a view only retires
        // the view — the owner's memory is not the view's to free.
        if (is_native_handle(packed)) {
            void* fin = nullptr;
            void* hp = nullptr;
            bool closed = false;
            {
                std::unique_lock<std::recursive_mutex> lk;
                if (opaque_alloc_mu_ != nullptr)
                    lk = std::unique_lock<std::recursive_mutex>(*opaque_alloc_mu_);
                closed = take_native_handle(*oh, packed, fin, hp);
            }
            if (closed)
                run_native_finalizer(fin, hp);
            return make_void();
        }
        if (is_native_view(packed)) {
            std::unique_lock<std::recursive_mutex> lk;
            if (opaque_alloc_mu_ != nullptr)
                lk = std::unique_lock<std::recursive_mutex>(*opaque_alloc_mu_);
            retire_native_view(*oh, packed);
            return make_void();
        }
        auto it = opaque_sizes_.find(ptr);
        if (it == opaque_sizes_.end()) {
            // Raw c-opaque or already freed untracked pointer.
            ++free_unknown_total_;
        } else {
            // Issue #4068: drop interior slots inside this block before
            // the libc free. Ephemeral alias entries are not in this range.
            aura::ast::forget_struct_interior_slots_covering(ptr, it->second);
            opaque_sizes_.erase(it);
        }
        ::aura::core::c_free(ptr);
        // recycle drops the alias from the pointer still stored in the slot,
        // then nulls it and bumps the generation.
        recycle_opaque_slot(*oh, packed);
        return make_void();
    });

    // Issue #1230 / #2628: (engine:metrics "ffi:opaque-stats") → count.
    // Facade-only via prim_registrar intercept (is_legacy_stats_name: *-stats).
    // Avoid add("…") string-literal form so inventory/docs scanners skip it.
    {
        const std::string opaque_stats_name = "ffi:opaque-stats";
        add(opaque_stats_name, [this](std::span<const EvalValue>) -> EvalValue {
            (void)opaque_total_bytes();
            return make_int(static_cast<std::int64_t>(opaque_count()));
        });
    }
}

// Issue #5033: c-struct-size / c-struct-set! / c-struct-ref field access.
void FFIRuntime::register_struct_primitives(
    RegisterFn add, ::aura::compiler::LockedStringHeap* sh, std::vector<void*>* oh,
    std::array<std::uint64_t, ::aura::scale::kBits16>* coverage_counters) {
    add("c-struct-size", [this](std::span<const EvalValue> a) -> EvalValue {
        FfiRenderHotpathGuard hp;
        std::size_t total = 0;
        for (auto& arg : a) {
            if (types::is_int(arg))
                total += static_cast<std::size_t>(types::as_int(arg));
        }
        return make_int(static_cast<std::int64_t>(total));
    });

    add("c-struct-set!", [this, oh, coverage_counters](std::span<const EvalValue> a) -> EvalValue {
        FfiRenderHotpathGuard hp;
        if (coverage_counters)
            (*coverage_counters)[8]++;
        if (a.size() < 3 || !types::is_opaque(a[0]) || !types::is_int(a[1]))
            return make_void();
        const auto base_packed = types::as_opaque_idx(a[0]);
        if (types::as_int(a[1]) < 0)
            return make_void();
        // A stale base must not memcpy through the new tenant.
        std::uint32_t oi = 0;
        if (!locate_opaque(*oh, base_packed, oi))
            return make_void();
        // Issue #4396: production_defaults_active and
        // densify_in_flight_for(densify_eval_id_) or !window_would_allow_mutate
        // refuse before memcpy. Recycle may already have reused this address.
        if (production_c_struct_densify_old_refuse(densify_eval_id_))
            return make_void();
        auto offset = static_cast<std::size_t>(types::as_int(a[1]));
        // Issue #4416: copy (*oh)[oi] under opaque_alloc_mu_, drop it, then
        // bind_temporary_moving_live_ptr_any_arena + own_noted across memcpy.
        // A later production_c_struct_densify_old_refuse fail-closes.
        // oi is the raw slot, not the packed index.
        aura::ast::TemporaryMovingLivePtrCanary base_canary;
        char* base = nullptr;
        if (!production_c_struct_hold_base(oh, oi, opaque_alloc_mu_, densify_eval_id_, base,
                                           base_canary))
            return make_void();
        auto& val = a[2];
        // Issue #980: bounds check against c-alloc tracked size.
        auto need = [&](std::size_t nbytes) -> bool {
            auto it = opaque_sizes_.find(base);
            if (it == opaque_sizes_.end())
                return true; // unknown size (raw c-opaque) — legacy allow
            return offset <= it->second && nbytes <= it->second - offset;
        };
        if (types::is_int(val)) {
            auto v = types::as_int(val);
            if (!need(sizeof(v)))
                return make_void();
            std::memcpy(base + offset, &v, sizeof(v));
            // Issue #4244: the "pointer-sized int" FFI pattern can carry a
            // live arena address. Under Moving a resolving pattern (any live
            // arena's last_object_remap_ key or dtor_index_ live-tracked)
            // joins the durable interior-slot inventory (#4068 re-arm) so
            // the next densify rewrites this word; a non-arena int stays a
            // plain memcpy (Soft/Off zero extra remap — helper early-returns).
            if constexpr (sizeof(v) == sizeof(void*)) {
                (void)aura::ast::cover_interior_int_pattern_for_densify(
                    aura::compiler::pointer_slot_at(base, offset), static_cast<std::uintptr_t>(v));
            }
        } else if (types::is_float(val)) {
            auto v = types::as_float(val);
            if (!need(sizeof(v)))
                return make_void();
            std::memcpy(base + offset, &v, sizeof(v));
            // Issue #4244: float bits can alias a live arena address the
            // same way — same resolve + durable-slot contract as the int
            // arm above.
            if constexpr (sizeof(v) == sizeof(void*)) {
                std::uintptr_t pattern = 0;
                std::memcpy(&pattern, &v, sizeof(pattern));
                (void)aura::ast::cover_interior_int_pattern_for_densify(
                    aura::compiler::pointer_slot_at(base, offset), pattern);
            }
        } else if (types::is_opaque(val)) {
            const auto vpacked = types::as_opaque_idx(val);
            const auto vslot = types::opaque_slot_index(vpacked);
            void* ptr = nullptr;
            std::uint32_t vi = 0;
            if (vslot >= oh->size()) {
                ptr = nullptr; // out of range: write a null, as before
            } else if (!locate_opaque(*oh, vpacked, vi)) {
                // Stale: do not store the new tenant's pointer.
                return make_void();
            } else {
                ptr = (*oh)[vi];
            }
            if (!need(sizeof(ptr)))
                return make_void();
            std::memcpy(base + offset, &ptr, sizeof(ptr));
            // Issue #3947: interior opaque store is a live void** at
            // base+offset. Slot rewrite covers arena-tracked aliases
            // (same triad as opaque_heap_element_cover_or_required_fail).
            // libc-heap / external with no arena alias: helper EXEMPT
            // when !Moving (Soft/Off zero extra). Required + no slot
            // fail-closes — after memcpy the interior slot is live.
            void** interior = aura::compiler::pointer_slot_at(base, offset);
            if (!aura::ast::opaque_heap_element_cover_or_required_fail(ptr, interior,
                                                                       "struct-interior")) {
                std::memset(base + offset, 0, sizeof(ptr));
                return make_void();
            }
            // Issue #4068: the cover helper's queue entry is consumed at
            // the end of this Moving window. The interior word lives at a
            // stable libc-heap base+offset, so re-arm it on the durable
            // side of the same inventory. Soft/Off: helper EXEMPT, this
            // register is a no-op.
            aura::ast::register_struct_interior_slot_for_densify(interior);
        }
        return make_void();
    });

    add("c-struct-ref", [this, oh, coverage_counters](std::span<const EvalValue> a) -> EvalValue {
        FfiRenderHotpathGuard hp;
        if (coverage_counters)
            (*coverage_counters)[8]++;
        if (a.size() < 3 || !types::is_opaque(a[0]) || !types::is_int(a[1]) || !types::is_int(a[2]))
            return make_int(0);
        const auto base_packed = types::as_opaque_idx(a[0]);
        if (types::as_int(a[1]) < 0)
            return make_int(0);
        // A stale base must not memcpy through the new tenant.
        std::uint32_t oi = 0;
        if (!locate_opaque(*oh, base_packed, oi))
            return make_int(0);
        // Issue #4396: production_defaults_active and
        // densify_in_flight_for(densify_eval_id_) or !window_would_allow_mutate
        // refuse before memcpy. Returns 0 so a ref can prove the set missed.
        if (production_c_struct_densify_old_refuse(densify_eval_id_))
            return make_int(0);
        auto offset = static_cast<std::size_t>(types::as_int(a[1]));
        auto type = static_cast<int>(types::as_int(a[2]));
        // Issue #4416: copy (*oh)[oi] under opaque_alloc_mu_, drop it, then
        // bind_temporary_moving_live_ptr_any_arena + own_noted across memcpy.
        // A later production_c_struct_densify_old_refuse fail-closes.
        // oi is the raw slot, not the packed index.
        aura::ast::TemporaryMovingLivePtrCanary base_canary;
        char* base = nullptr;
        if (!production_c_struct_hold_base(oh, oi, opaque_alloc_mu_, densify_eval_id_, base,
                                           base_canary))
            return make_int(0);
        auto need = [&](std::size_t nbytes) -> bool {
            auto it = opaque_sizes_.find(base);
            if (it == opaque_sizes_.end())
                return true;
            return offset <= it->second && nbytes <= it->second - offset;
        };
        if (type == 0) {
            std::int64_t v = 0;
            if (!need(sizeof(v)))
                return make_int(0);
            std::memcpy(&v, base + offset, sizeof(v));
            return make_int(v);
        } else if (type == 1) {
            double v = 0;
            if (!need(sizeof(v)))
                return make_int(0);
            std::memcpy(&v, base + offset, sizeof(v));
            return types::make_float(v);
        } else if (type == 2) {
            void* ptr = nullptr;
            if (!need(sizeof(ptr)))
                return make_int(0);
            std::memcpy(&ptr, base + offset, sizeof(ptr));
            // Issue #4386: feature-on push takes the Evaluator's alloc mutex
            // then the rewrite mutex and stores the published new address.
            // The element address is not enqueued — realloc would free it
            // under the slot walk. Feature-off stays the unlocked push.
            const bool moving_gate = opaque_alloc_mu_ != nullptr && opaque_rewrite_mu_ != nullptr &&
                                     aura::ast::moving_compact_feature_enabled() != 0;
            std::unique_lock<std::recursive_mutex> moving_alloc;
            std::unique_lock<std::mutex> moving_rewrite;
            if (moving_gate) {
                moving_alloc = std::unique_lock<std::recursive_mutex>(*opaque_alloc_mu_);
                moving_rewrite = std::unique_lock<std::mutex>(*opaque_rewrite_mu_);
                if (opaque_rewrite_ && ptr) {
                    auto found = opaque_rewrite_->find(ptr);
                    if (found != opaque_rewrite_->end() && found->second)
                        ptr = found->second;
                }
            }
            // Issue #4556: a pointer field read repeatedly (polling a
            // native struct) reuses the slot minted for the same address.
            if (auto reuse = reuse_opaque_alias(oh, ptr))
                return types::make_opaque(*reuse);
            auto ni = mint_opaque_slot(*oh, ptr);
            if (ni == ~std::uint64_t{0}) {
                const auto slot = static_cast<std::uint32_t>(oh->size());
                oh->push_back(ptr);
                note_appended_opaque(*oh);
                ni = types::pack_opaque_index(slot, 0);
            }
            const auto ni_slot = types::opaque_slot_index(ni);
            // Issue #3022 / #3057 / #3274 / #3533: opaque-struct-copy may alias
            // an arena-tracked object (densify-tracked). Under production Moving
            // the alias joins the pin/slot/EXEMPT triad via slot-rewrite cover
            // (stable value slot, not this element) + #3210 canary
            // fail-closed backstop; Soft/Off falls back to EXEMPT (zero extra).
            // Required + no slot fail-closes at create (no live untracked ptr).
            // GENERAL_OBJECT_PIN_EXEMPT: opaque-struct-copy
            // note_ffi_opaque_alias_densify_cover (via required helper)
            void** slot = ni_slot < oh->size() ? &(*oh)[ni_slot] : nullptr;
            if (!aura::ast::opaque_heap_element_cover_or_required_fail(
                    ptr, slot, "opaque-struct-copy", /*enqueue_slot=*/!moving_gate)) {
                // A freelist mint must not pop_back the heap's tail.
                abandon_opaque_slot(*oh, ni);
                return make_int(0);
            }
            if (ptr != nullptr)
                opaque_alias_slot_[ptr] = ni;
            return types::make_opaque(ni);
        }
        return make_int(0);
    });
}

// Issue #5033: ffi:pin-buffer / ffi:unpin-buffer / query:ffi-pin-count.
void FFIRuntime::register_pin_primitives(RegisterFn add) {
    // Issue #2626: c-render-* / c-present / c-ansi-emit removed.

    // Issue #2005 / #2048: shared FFI pin registry (single static — pin/unpin
    // and query:ffi-pin-count must share state). (ffi:pin-buffer) arms
    // g_ffi_pin_defer_depth so compact_sweep defers while any pin is live.
    {
        // File-scope-like statics at this block: one registry for all three prims.
        static std::vector<std::unique_ptr<aura::core::lifetime::LifetimePin>> g_ffi_pin_registry;
        static std::mutex g_ffi_pin_registry_mtx;

        add("ffi:pin-buffer", [](std::span<const EvalValue> a) -> EvalValue {
            if (a.size() < 2 || !types::is_int(a[0]) || !types::is_int(a[1]))
                return make_int(-1);
            void* ptr = aura::compiler::ptr_from_i64(types::as_int(a[0]));
            std::uint64_t gen = static_cast<std::uint64_t>(types::as_int(a[1]));
            std::uint64_t arena_id = (a.size() >= 3 && types::is_int(a[2]))
                                         ? static_cast<std::uint64_t>(types::as_int(a[2]))
                                         : 0;
            auto pin = std::make_unique<aura::core::lifetime::LifetimePin>();
            pin->pin(ptr, gen, arena_id);
            // Issue #3022: 4th arg != 0 → FfiOwned (blocks reclaim);
            // default FfiBorrowed (Moving allowed at PinOwner, live pin
            // still fail-closes Moving via live_pin_count).
            const bool owned = a.size() >= 4 && types::is_int(a[3]) && types::as_int(a[3]) != 0;
            if (owned)
                pin->mark_ffi_owned();
            else
                pin->mark_ffi_handoff(); // #2048: handoff signal on pin
            aura::gc_hooks::arm_ffi_pin_defer();
            std::scoped_lock<std::mutex> lock(g_ffi_pin_registry_mtx);
            const std::int64_t handle = static_cast<std::int64_t>(g_ffi_pin_registry.size());
            g_ffi_pin_registry.push_back(std::move(pin));
            return make_int(handle);
        });
        add("ffi:unpin-buffer", [](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty() || !types::is_int(a[0]))
                return make_int(0);
            const std::size_t idx = static_cast<std::size_t>(types::as_int(a[0]));
            std::scoped_lock<std::mutex> lock(g_ffi_pin_registry_mtx);
            if (idx >= g_ffi_pin_registry.size() || !g_ffi_pin_registry[idx])
                return make_int(0);
            g_ffi_pin_registry[idx]->unpin_on_compact();
            g_ffi_pin_registry[idx].reset();
            aura::gc_hooks::release_ffi_pin_defer();
            return make_int(1);
        });
        // Issue #2005 / #2048: (query:ffi-pin-count) → live FFI LifetimePin count.
        sink_query_prim("query:ffi-pin-count", [](std::span<const EvalValue>) -> EvalValue {
            std::scoped_lock<std::mutex> lock(g_ffi_pin_registry_mtx);
            std::int64_t n = 0;
            for (const auto& p : g_ffi_pin_registry)
                if (p && p->pinned())
                    ++n;
            return make_int(n);
        });
    }
}

std::uint64_t FFIRuntime::mint_opaque_slot(std::vector<void*>& oh, void* p) {
    sync_opaque_generation(oh.size());
    return mint_opaque_slot_presized(oh, p);
}

std::uint64_t FFIRuntime::mint_opaque_slot_presized(std::vector<void*>& oh, void* p) {
    while (!opaque_freelist_.empty()) {
        const auto slot = opaque_freelist_.back();
        opaque_freelist_.pop_back();
        if (static_cast<std::size_t>(slot) >= oh.size())
            continue;
        if (slot < opaque_on_freelist_.size())
            opaque_on_freelist_[slot] = 0;
        oh[slot] = p;
        const auto gen = slot < opaque_generation_.size() ? opaque_generation_[slot] : 0u;
        return types::pack_opaque_index(slot, gen);
    }
    // Caller appends. ~0 is not a packed index (see the declaration).
    return ~std::uint64_t{0};
}

void FFIRuntime::abandon_opaque_slot(std::vector<void*>& oh, std::uint64_t packed) {
    const auto slot = types::opaque_slot_index(packed);
    const auto gen = types::opaque_generation_of(packed);
    const bool on_list = slot < opaque_on_freelist_.size() && opaque_on_freelist_[slot] != 0;
    const bool fresh_tail = static_cast<std::size_t>(slot) + 1 == oh.size() && gen == 0 && !on_list;
    if (fresh_tail) {
        if (oh[slot] != nullptr)
            drop_alias_for_slot(oh[slot], slot);
        oh.pop_back();
        bump_opaque_meta_epoch();
        if (opaque_generation_.size() > oh.size())
            opaque_generation_.resize(oh.size());
        if (opaque_on_freelist_.size() > oh.size())
            opaque_on_freelist_.resize(oh.size());
        return;
    }
    recycle_opaque_slot(oh, packed);
}

void FFIRuntime::recycle_opaque_slot(std::vector<void*>& oh, std::uint64_t packed) {
    const auto slot = types::opaque_slot_index(packed);
    if (static_cast<std::size_t>(slot) >= oh.size())
        return;
    if (!generation_matches(slot, types::opaque_generation_of(packed)))
        return;
    sync_opaque_generation(oh.size());
    if (opaque_on_freelist_[slot] != 0)
        return;
    drop_alias_for_slot(oh[slot], slot);
    oh[slot] = nullptr;
    bump_opaque_meta_epoch();
    auto& g = opaque_generation_[slot];
    if (g >= kOpaqueGenMax)
        return;
    ++g;
    opaque_freelist_.push_back(slot);
    opaque_on_freelist_[slot] = 1;
}

std::vector<std::pair<void*, void*>>
FFIRuntime::drain_native_finalizers(const std::vector<void*>& oh) {
    std::vector<std::pair<void*, void*>> out;
    for (const auto& [slot, h] : native_handles_) {
        if (h.finalizer == nullptr || slot >= oh.size() || oh[slot] == nullptr)
            continue;
        out.emplace_back(h.finalizer, h.fin_arg != nullptr ? h.fin_arg : oh[slot]);
        ++native_finalizers_run_;
    }
    native_views_.clear();
    native_handles_.clear();
    opaque_alias_slot_.clear();
    opaque_generation_.clear();
    opaque_freelist_.clear();
    opaque_on_freelist_.clear();
    bump_opaque_meta_epoch();
    return out;
}

void FFIRuntime::mark_live_view_owners(std::span<aura::compiler::Mark> seen) const {
    const auto n = native_views_.extent();
    for (std::size_t slot = 0; slot < n; ++slot) {
        if (slot < seen.size() && aura::compiler::is_dead(seen[slot]))
            continue;
        const auto* found = native_views_.find(slot);
        if (found == nullptr)
            continue;
        const auto& v = *found;
        if (v.owner >= seen.size())
            continue;
        if (opaque_generation_at(v.owner) != v.owner_gen)
            continue;
        seen[v.owner] = aura::compiler::Mark::Old;
    }
}

std::vector<std::pair<void*, void*>>
FFIRuntime::take_unreachable_handles(std::vector<void*>& oh,
                                     std::span<const aura::compiler::Mark> seen) {
    std::vector<std::size_t> doomed;
    doomed.reserve(native_handles_.size());
    for (const auto& [slot, h] : native_handles_) {
        (void)h;
        if (slot >= seen.size() || aura::compiler::is_live(seen[slot]))
            continue;
        doomed.push_back(slot);
    }
    bump_opaque_meta_epoch();
    std::vector<std::pair<void*, void*>> out;
    for (const auto slot : doomed) {
        if (slot >= oh.size()) {
            native_handles_.erase(slot);
            continue;
        }
        const auto gen = opaque_generation_at(slot);
        const auto packed = types::pack_opaque_index(static_cast<std::uint32_t>(slot), gen);
        void* fin = nullptr;
        void* ptr = nullptr;
        if (!take_native_handle(oh, packed, fin, ptr)) {
            native_handles_.erase(slot);
            continue;
        }
        if (fin != nullptr && ptr != nullptr)
            out.emplace_back(fin, ptr);
    }
    return out;
}

std::size_t FFIRuntime::recycle_unreachable_views(std::vector<void*>& handles,
                                                  std::span<const aura::compiler::Mark> seen) {
    std::vector<std::size_t> doomed;
    const auto n_views = std::min(native_views_.extent(), seen.size());
    for (std::size_t slot = 0; slot < n_views; ++slot) {
        if (aura::compiler::is_dead(seen[slot]) && native_views_.find(slot) != nullptr)
            doomed.push_back(slot);
    }
    std::size_t n = 0;
    if (!doomed.empty())
        bump_opaque_meta_epoch();
    for (const auto slot : doomed) {
        if (slot >= handles.size()) {
            native_views_.erase(slot);
            continue;
        }
        retire_native_view(handles, types::pack_opaque_index(static_cast<std::uint32_t>(slot),
                                                             opaque_generation_at(slot)));
        ++n;
    }
    return n;
}

} // namespace aura::compiler
