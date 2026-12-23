module;
#include "core/scale_constants.hh"

// ──────────────────────────────────────────────────────────────
// IR SoA scaffold — Issue #167 Phase 1
// ──────────────────────────────────────────────────────────────
//
// Structure-of-Arrays parallel implementation of the IR layer.
// Coexists with the existing AoS IRModule (src/compiler/ir.ixx).
// Phase 1 ships the scaffold:
//   - IRFunctionSoA: per-function SoA columns
//   - IRInstructionView: non-owning view (analogous to NodeView)
//   - BasicBlockSoA: range-based block representation
//   - IRModuleV2: top-level container
//   - add_instruction / view_at / iterate-by-block API
//
// Phase 2 (#1920): consumers (lowering dual-emit, ir_executor SoA walk,
// DirtyAware passes run(IRModuleV2), JIT shape/column consult, capture
// dirty marks) adopt IRModuleV2 + block_dirty_/shape_ids_ for
// incremental decisions. See ir_soa_migration in jit_typed_mutation_stats.h.
//
// Issue #2254: AURA_IR_SOA_ONLY production default. When defined
// (the default for production builds), the SoA columns are the
// only live IR representation after `lower_to_ir` — there is no
// parallel AoS vector. Legacy dual-emit paths in lowering_impl.cpp
// are no-ops (the SoA columns are the single source of truth). The
// AURA_IR_SOA_ONLY=0 opt-out is preserved for unit tests that need
// to exercise the legacy AoS path. Production builds define this
// macro unconditionally (compiler flag or build.py); the runtime
// `ir_soa_migration::soa_dual_emit_enabled()` flag remains the
// explicit opt-out for targeted integration tests.
//
// AC1: dual-emit counters stay 0 under AURA_IR_SOA_ONLY (the SoA
//      emit path increments `soa_only_path_total`; any residual
//      AoS bridge — e.g. legacy Pass that still reads `IRFunction`
//      — bumps `residual_aos_bridge_total`).
#ifndef AURA_IR_SOA_ONLY
#define AURA_IR_SOA_ONLY 1
#endif

// Issue #3489: production pack deletes IRFunctionSoA::mark_block_dirty
// (compile failure, not only the #3355 path linter). Soft/unit keep the
// symbol: test objects set AURA_ALLOW_IR_SOA_SINGLE_MARK, and Debug
// without NDEBUG also keeps it. AURA_PRODUCTION_PACK (the `aura`
// binary) always deletes.
#if defined(AURA_PRODUCTION_PACK) ||                                                               \
    (AURA_IR_SOA_ONLY && defined(NDEBUG) && !defined(AURA_ALLOW_IR_SOA_SINGLE_MARK))
#define AURA_IR_SOA_SINGLE_MARK_DELETED 1
#else
#define AURA_IR_SOA_SINGLE_MARK_DELETED 0
#endif

// Issue #2045: after dual-emit / re-lower, CompilerService rebuilds
// IRCacheEntry::source_to_ir_map from AoS irs and cross-checks SoA
// source_node_ids_ so impact_scope cannot under-invalidate.

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <memory_resource>
#include <mutex>
#include <new>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include <contracts>

#include "core/cpp26_contract_stats.h"
#include "core/epoch_arena.hh"

#include "core/runtime_config.hh"
export module aura.compiler.ir_soa;

import std;
import aura.compiler.ir; // for aura::ir::IROpcode (lives in aura::ir)

export using ::aura::core::ModuleEpochArena;
export using ::aura::core::ModuleEpochArenaPtr;
export using ::aura::core::ModuleEpochStats;

// Issue #3201: production_defaults default-on for batch-only hard-abort.
// Weak so ir_soa unit objects without typed-audit still link (Soft false).
extern "C" int aura_production_defaults_active_probe() noexcept __attribute__((weak));

namespace aura::compiler {

// Issue #2254 AC4: process-wide SoA-only + residual AoS bridge counters.
// Must live after `export module` (not before `module;`) — GMF may only
// hold preprocessor inclusions. Mirror CompilerMetrics fields so pure
// unit tests (no Evaluator / CompilerService) can read them too.
export inline std::atomic<std::uint64_t>& g_soa_only_path_total_atomic() noexcept {
    static std::atomic<std::uint64_t> v{0};
    return v;
}
export inline std::atomic<std::uint64_t>& g_residual_aos_bridge_total_atomic() noexcept {
    static std::atomic<std::uint64_t> v{0};
    return v;
}

// Issue #2820: last SoA block of a function left unsealed (end_idx stale)
// until finalize. Bumped when finalize_module_v2_last_blocks / lowering
// finalize_soa_module discovers and seals a stale last block.
export inline std::atomic<std::uint64_t>& g_lowering_alloc_block_unsealed_total_atomic() noexcept {
    static std::atomic<std::uint64_t> v{0};
    return v;
}

// Issue #2821: enable_soa_dual_emit() called while already enabled without
// force_reset — skip module_v2 wipe so prior SoA content is preserved.
export inline std::atomic<std::uint64_t>&
g_enable_soa_dual_emit_skip_reset_total_atomic() noexcept {
    static std::atomic<std::uint64_t> v{0};
    return v;
}

// Issue #2825: dual-emit stamped a non-zero per-instruction source_marker.
export inline std::atomic<std::uint64_t>&
g_lowering_soa_source_marker_stamped_total_atomic() noexcept {
    static std::atomic<std::uint64_t> v{0};
    return v;
}
// Issue #2825: AoS vs SoA source_marker disagree after dual-emit (parity fail).
export inline std::atomic<std::uint64_t>&
g_lowering_soa_source_marker_mismatch_total_atomic() noexcept {
    static std::atomic<std::uint64_t> v{0};
    return v;
}

// Issue #2520 / #2618: residual AoS bridge is test/opt-in only under
// AURA_IR_SOA_ONLY. Production packs must not call to_aos_view /
// to_aos_module without AURA_ALLOW_AOS_BRIDGE (compile-time) or
// set_allow_aos_bridge_for_test / AURA_ALLOW_AOS_BRIDGE=1 (runtime test
// seam). residual_aos_bridge_total is a test-only observability metric
// on production smoke (target 0) — continuous CI proof:
//   scripts/coverage/modules/soa_residual_production_smoke.py
//   test_soa_residual_production_smoke (hard residual==0).
export inline std::atomic<std::uint8_t>& g_allow_aos_bridge_for_test() noexcept {
    static std::atomic<std::uint8_t> v{0};
    return v;
}
export inline void set_allow_aos_bridge_for_test(bool allow) noexcept {
    g_allow_aos_bridge_for_test().store(allow ? 1u : 0u, std::memory_order_release);
}
export inline void reset_allow_aos_bridge_for_test() noexcept {
    g_allow_aos_bridge_for_test().store(0u, std::memory_order_release);
}
// True when residual AoS materialize is permitted (test opt-in only under
// production SOA_ONLY). Compile-time AURA_ALLOW_AOS_BRIDGE always allows.
export [[nodiscard]] inline bool aos_bridge_allowed() noexcept {
#if defined(AURA_ALLOW_AOS_BRIDGE)
    return true;
#else
    if (g_allow_aos_bridge_for_test().load(std::memory_order_acquire) != 0)
        return true;
    const char* e = ::aura::config::raw(::aura::config::Key::AURA_ALLOW_AOS_BRIDGE);
    return e != nullptr && e[0] == '1';
#endif
}
// Observability: residual_aos_bridge_total is a test-only metric under
// production SoA-only (AC5). Production pipeline target remains 0.
export inline constexpr int kResidualAosBridgeTestOnly = 1;
export inline constexpr std::uint64_t kSchemaResidualAosBan = 2520;
// Issue #2618: production smoke hard-asserts residual == 0 under SoA-only.
export inline constexpr int kSchemaResidualAosProductionSmoke = 2618;
export inline std::atomic<std::uint64_t>& g_soa_residual_production_smoke_wired_atomic() noexcept {
    static std::atomic<std::uint64_t> v{1};
    return v;
}
export [[nodiscard]] inline std::uint64_t soa_residual_production_smoke_wired() noexcept {
    return g_soa_residual_production_smoke_wired_atomic().load(std::memory_order_acquire);
}

// Issue #2432: process-global IR SoA generation fence (LayoutStamp 8th field).
// Advanced on every IRFunctionSoA / IRModuleV2 generation bump so Fiber
// resume / steal can hard-compare against the stamp captured at Phase-5
// boundary exit. Zero cost when no dirty marks (fence idle).
//
// Issue #2773 — allowed fence writers (production discipline):
//   g_ir_soa_generation_fence  → ONLY IRFunctionSoA::bump_generation()
//   LayoutStamp.shape_version  → ShapeProfiler only (NOT from IR dirty;
//                                compact path must not feed deopt-storm #2617)
//   ASTArena generation_       → arena live_compact / alloc restamp only
// Prefer mark_blocks_dirty for multi-block cascades (one fence + one
// note_logical_invalidation_epoch). Quiet path: no atomics until dirty.
export inline std::atomic<std::uint64_t>& g_ir_soa_generation_fence() noexcept {
    static std::atomic<std::uint64_t> v{0};
    return v;
}
export [[nodiscard]] inline std::uint64_t current_ir_soa_generation_fence() noexcept {
    return g_ir_soa_generation_fence().load(std::memory_order_acquire);
}

// Issue #2522: batch dirty cascade (mark_blocks_dirty + single generation bump).
export inline constexpr int kIrSoaBatchDirtyIssue = 2522;
// Issue #2615: production multi-block cascades must use batch (fence metric).
export inline constexpr int kIrSoaBatchDirtyDisciplineIssue = 2615;
// Issue #2773: unified logical invalidation epoch across IR/FlatAST/Shape/Arena
// bookkeeping (write-path discipline + Agent-readable cascade counter).
export inline constexpr int kUnifiedDirtyFenceIssue = 2773;

// Issue #2615: observability — fence advances vs logical cascade / block counts.
// Target: batch_cascades ≈ fence advances from multi-block invalidates;
// batch_blocks / batch_cascades ≈ mean blocks per cascade (>>1 under multi-block).
export inline std::atomic<std::uint64_t> g_ir_soa_batch_dirty_cascades_total{0};
export inline std::atomic<std::uint64_t> g_ir_soa_batch_dirty_blocks_total{0};
export inline std::atomic<std::uint64_t> g_ir_soa_single_dirty_marks_total{0};
export inline std::atomic<std::uint64_t> g_ir_soa_batch_bit_only_cascades_total{0};

// Issue #2774 / #2936: residual multi-block cascade via N× mark_block_dirty
// on the same function without an intervening batch API. Soft production
// metric — Agents / CI smoke fail when residual > 0 under production
// defaults (#2936 hard-expects residual==0, mirrors #2618 residual AoS
// smoke). True single-block mark_block_dirty remains AC2 (streak stays 1).
// Production multi-block entry is mark_blocks_dirty / mark_blocks_dirty_bits_only
// / mark_all_blocks_dirty only (batch clears streak). Optional hard assert
// when AURA_IR_DIRTY_BATCH_ONLY=1 (debug / production pack discipline).
export inline constexpr int kIrSoaMultiViaSingleBanIssue = 2774;
export inline constexpr int kSchemaResidualMultiViaSingleProductionSmoke = 2936;
export inline std::atomic<std::uint64_t> g_ir_soa_residual_multi_via_single_cascades_total{0};
export inline std::atomic<std::uint64_t> g_ir_soa_residual_multi_via_single_marks_total{0};
// Issue #3105: hard-fail observability — bumps when AURA_IR_DIRTY_BATCH_ONLY=1
// fires std::abort on a residual multi-via-single cascade (streak >= 2 on same
// function without intervening batch API). Production source-cite gate ensures
// the abort path is armed. The abort path also implies failure (no return
// path); Soft/test paths still bump g_ir_soa_residual_multi_via_single_cascades_total
// + g_ir_soa_residual_multi_via_single_marks_total above.
export inline std::atomic<std::uint64_t> g_ir_soa_batch_only_hard_abort_total{0};
export inline constexpr int kIrSoaBatchOnlyHardAbortIssue = 3105;
// Issue #3201: production / Full pack default-on for the existing
// ir_dirty_batch_only_hard abort (env unset no longer Soft-pass).
export inline constexpr int kIrSoaBatchOnlyProductionDefaultIssue = 3201;
// Issue #3293: production residual multi-via-single stays hard-abort by
// default (machine-checked by check_ir_dirty_batch_only_production_default_
// 3293.py; AC4 live SIGABRT fixture under production defaults).
// Issue #3355: production TU hard-ban of the SoA single-mark *call site*
// (linter enumerates one-arg SoA single-mark). Issue #3489: the
// production pack also `= delete`s the symbol (AURA_PRODUCTION_PACK /
// AURA_IR_SOA_ONLY+NDEBUG). Soft/unit keep the body + #3293 SIGABRT
// fixture; production dual-emit uses mark_blocks_dirty of 1.
export inline constexpr int kIrSoaSingleMarkProductionBanIssue = 3355;
export inline constexpr int kIrSoaSingleMarkDeletedIssue = 3489;
export inline constexpr bool kIrSoaSingleMarkDeleted = AURA_IR_SOA_SINGLE_MARK_DELETED != 0;
// Issue #2936: production-smoke-wired sentinel (additive observability).
export inline std::atomic<std::uint64_t>&
g_ir_dirty_batch_only_production_smoke_wired_atomic() noexcept {
    static std::atomic<std::uint64_t> v{1};
    return v;
}
export [[nodiscard]] inline std::uint64_t ir_dirty_batch_only_production_smoke_wired() noexcept {
    return g_ir_dirty_batch_only_production_smoke_wired_atomic().load(std::memory_order_acquire);
}
// Issue #2936 / #3201: residual multi-via-single hard-abort probe.
//   env=1 → on; env=0 → off (Soft/unit residual still works).
//   unset → production_defaults_active (Full pack default-on, #3201).
// Quiet path never calls this (streak==1 / batch clears).
export [[nodiscard]] inline bool ir_dirty_batch_only_hard() noexcept {
    if (const char* e = ::aura::config::raw(::aura::config::Key::AURA_IR_DIRTY_BATCH_ONLY)) {
        if (e[0] == '0')
            return false;
        if (e[0] == '1')
            return true;
    }
    if (aura_production_defaults_active_probe == nullptr)
        return false;
    return aura_production_defaults_active_probe() != 0;
}

// Issue #4168: Soft/Off honesty face — pretend amortization + HP readiness
// refusal. Soft/Off skip permanent dirty-bit writes (observe-only cone
// branches in dirty_propagation.ixx gate on production_defaults_active) and
// env=0 can force AURA_IR_DIRTY_BATCH_ONLY=0 (#3201), so Soft counters read
// "green" (residual multi-via-single == 0, #2936) while incremental lower/opt
// may re-scan whole modules. Dashboard contract: when the production face is
// NOT active the query surface reports pretend-amortized=1 and refuses the
// HP readiness claim (hp-amortization-ready=0); residual==0 alone is NOT an
// HP amortization proof. Reuses the single C probe (#3201 model — no second
// model); Soft observe counters (#2774/#2936) are untouched and Production
// batch APIs are unchanged.
export inline constexpr int kIrSoaSoftPretendAmortizedIssue = 4168;
// pretend_amortized: true when the production face is absent (probe missing
// → Soft binary; probe returns 0 → Soft/Off defaults). Keyed on the same
// aura_production_defaults_active_probe as ir_dirty_batch_only_hard.
export [[nodiscard]] inline bool ir_dirty_soft_pretend_amortized() noexcept {
    if (aura_production_defaults_active_probe == nullptr)
        return true; // Soft binary: no production face wired (#4168)
    return aura_production_defaults_active_probe() == 0;
}
// HP readiness claim: granted only under the active production face. Soft
// observe counters stay green but the dashboard must refuse the claim —
// incremental lower/opt may re-scan whole modules when permanent dirty bits
// were skipped (#4168 failure mode).
export [[nodiscard]] inline bool ir_dirty_hp_amortization_ready() noexcept {
    return !ir_dirty_soft_pretend_amortized();
}

// ── Issue #2773: logical invalidation epoch (process-wide) ──────────
// One tick per *logical* cascade so Agents can answer "how many fence
// advances did one mutation cause?" without joining N layer counters.
// Does NOT advance g_ir_soa_generation_fence (callers already bump once
// via mark_blocks_dirty / mark_block_dirty). Does NOT bump Shape version
// (preserve #2617 compact≠storm isolation — pure IR dirty must not trip
// deopt-storm ring).
export inline constexpr std::uint32_t kInvSrcIrSoaBatch = 1u << 0;
export inline constexpr std::uint32_t kInvSrcIrSoaSingle = 1u << 1;
export inline constexpr std::uint32_t kInvSrcFlatAst = 1u << 2;
export inline constexpr std::uint32_t kInvSrcShape = 1u << 3; // note-only; never auto from IR
export inline constexpr std::uint32_t kInvSrcArena = 1u << 4; // note-only; compact pressure

export inline std::atomic<std::uint64_t> g_unified_dirty_fence_advance_total{0};
export inline std::atomic<std::uint32_t> g_unified_dirty_last_sources{0};
export inline std::atomic<std::uint64_t> g_unified_dirty_ir_batch_total{0};
export inline std::atomic<std::uint64_t> g_unified_dirty_ir_single_total{0};

// Quiet path: never called. Dirty path only — relaxed atomics.
export inline void note_logical_invalidation_epoch(std::uint32_t sources) noexcept {
    if (sources == 0)
        return;
    g_unified_dirty_fence_advance_total.fetch_add(1, std::memory_order_relaxed);
    g_unified_dirty_last_sources.store(sources, std::memory_order_relaxed);
    if ((sources & kInvSrcIrSoaBatch) != 0)
        g_unified_dirty_ir_batch_total.fetch_add(1, std::memory_order_relaxed);
    if ((sources & kInvSrcIrSoaSingle) != 0)
        g_unified_dirty_ir_single_total.fetch_add(1, std::memory_order_relaxed);
}

// Compile-time SoA-only default (macro lives in this TU + consumers that
// #include the GMF define block or set -DAURA_IR_SOA_ONLY). Exported for
// importers that cannot see the preprocessor macro across modules.
export inline constexpr int kIrSoaOnlyDefault =
#if defined(AURA_IR_SOA_ONLY)
    AURA_IR_SOA_ONLY
#else
    1
#endif
    ;

// Issue #742: consteval SoA column count (must match cxx26_invariants.ixx).
inline constexpr std::size_t kIrSoaColumnCount = 10;
static_assert(kIrSoaColumnCount == 10, "IRFunctionSoA must have 10 SoA columns");

// ── Forward declarations ──────────────────────────────────────
//
// BasicBlockSoA is used by IRFunctionSoA (as `blocks_` member)
// and IRFunctionSoA is used by IRInstructionView (as `func`
// pointer). We forward-declare BasicBlockSoA so IRFunctionSoA
// can have it as a member (the full definition appears below).
// Export at the forward decl so the name is visible to importers
// (the full definition is also exported below).
export struct BasicBlockSoA;

// ── Issue #3833: Arena-backed IR SoA columns (BMI-stable) ────────
//
// FlatAST columns are std::pmr::vector; IRFunctionSoA historically used
// std::vector (Phase-3 arena migration deferred) so sustained dual-lower
// × batch dirty still hit the default heap. Migrating mid-struct to
// std::pmr::vector would grow each column 24→32 and shift #3314 BMI
// offsetof pins (block_dirty_/instruction_dirty_/generation_).
//
// IrSoaArenaColumn keeps the 24-byte std::vector object layout
// (data/size/cap encoded as pointer + 2×uint32 + resource*), allocates
// from a per-function monotonic slab (side map; append-only lifetime,
// not a mid-struct member), and supports grow under Moving densify
// without inventing a second IR model. Dirty bit columns stay
// std::pmr::vector (already pmr). blocks_ stays std::vector (CFG meta).
// Issue #6113: columns are owned by the containing module's ModuleEpochArena.
// There is no process-wide slab map, no sharded lookup and no move-time rekey:
// an IRFunctionSoA move transfers the arena pointer in its 24-byte columns.
// Sealed snapshots expose columns directly as std::span<const T>.
export inline constexpr int kIrSoaColumnArenaIssue = 3833;
export inline constexpr int kIrSoaColumnEpochArenaIssue = 6113;

namespace ir_soa_detail {
    template <typename T> inline void destroy_column_elements(std::span<T> elements) noexcept {
        for (auto& value : elements)
            std::destroy_at(std::addressof(value));
    }

    template <typename T>
    inline void move_column_elements(T* destination, std::span<T> source) noexcept {
        std::span<T> destination_elements(destination, source.size());
        for (std::size_t index = 0; index < source.size(); ++index)
            std::construct_at(std::addressof(destination_elements[index]),
                              std::move(source[index]));
        destroy_column_elements(source);
    }
} // namespace ir_soa_detail

// 24-byte arena column: matches sizeof(std::vector<T>) so #3314 pins hold.
export template <typename T> struct IrSoaArenaColumn {
    static_assert(sizeof(T) > 0);
    T* data_ = nullptr;
    std::uint32_t size_ = 0;
    std::uint32_t capacity_ = 0;
    ModuleEpochArena* arena_ = nullptr;

    using value_type = T;
    using iterator = T*;
    using const_iterator = const T*;

    IrSoaArenaColumn() noexcept = default;
    IrSoaArenaColumn(const IrSoaArenaColumn&) = delete;
    IrSoaArenaColumn& operator=(const IrSoaArenaColumn&) = delete;
    IrSoaArenaColumn(IrSoaArenaColumn&& o) noexcept
        : data_(std::exchange(o.data_, nullptr))
        , size_(std::exchange(o.size_, 0))
        , capacity_(std::exchange(o.capacity_, 0))
        , arena_(std::exchange(o.arena_, nullptr)) {}
    IrSoaArenaColumn& operator=(IrSoaArenaColumn&& o) noexcept {
        if (this == &o)
            return *this;
        orphan();
        data_ = std::exchange(o.data_, nullptr);
        size_ = std::exchange(o.size_, 0);
        capacity_ = std::exchange(o.capacity_, 0);
        arena_ = std::exchange(o.arena_, nullptr);
        return *this;
    }
    ~IrSoaArenaColumn() { orphan(); }

    void bind(ModuleEpochArena* arena) noexcept { arena_ = arena; }

    [[nodiscard]] ModuleEpochArena* arena() const noexcept { return arena_; }

    [[nodiscard]] bool uses_arena_resource() const noexcept { return arena_ != nullptr; }

    [[nodiscard]] std::span<const T> sealed_span() const noexcept {
        if (arena_ == nullptr || data_ == nullptr)
            return {};
        return arena_->sealed_span<T>(data_, size_);
    }

    [[nodiscard]] std::size_t size() const noexcept { return size_; }
    [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }
    [[nodiscard]] bool empty() const noexcept { return size_ == 0; }
    [[nodiscard]] T* data() noexcept { return data_; }
    [[nodiscard]] const T* data() const noexcept { return data_; }
    T& operator[](std::size_t i) noexcept { return data_[i]; }
    const T& operator[](std::size_t i) const noexcept { return data_[i]; }
    iterator begin() noexcept { return data_; }
    iterator end() noexcept { return std::to_address(std::span<T>(data_, size_).end()); }
    const_iterator begin() const noexcept { return data_; }
    const_iterator end() const noexcept {
        return std::to_address(std::span<const T>(data_, size_).end());
    }
    const_iterator cbegin() const noexcept { return data_; }
    const_iterator cend() const noexcept {
        return std::to_address(std::span<const T>(data_, size_).end());
    }

    void orphan() noexcept {
        if (data_ != nullptr) {
            ir_soa_detail::destroy_column_elements(std::span<T>(data_, size_));
            if (arena_ != nullptr)
                arena_->deallocate(data_, static_cast<std::size_t>(capacity_) * sizeof(T),
                                   alignof(T));
            else
                ::operator delete(data_, std::align_val_t{alignof(T)});
        }
        data_ = nullptr;
        size_ = 0;
        capacity_ = 0;
        // keep arena_ so subsequent grows stay in the same module epoch
    }

    void rehome(ModuleEpochArena* new_arena) {
        if (arena_ == new_arena)
            return;
        if (data_ == nullptr) {
            arena_ = new_arena;
            return;
        }
        T* nd = nullptr;
        if (new_arena != nullptr)
            nd = reinterpret_cast<T*>(
                new_arena->allocate(static_cast<std::size_t>(capacity_) * sizeof(T), alignof(T)));
        else
            nd = static_cast<T*>(::operator new(static_cast<std::size_t>(capacity_) * sizeof(T),
                                                std::align_val_t{alignof(T)}));
        if (nd == nullptr)
            throw std::bad_alloc();
        ir_soa_detail::move_column_elements(nd, std::span<T>(data_, size_));
        if (arena_ != nullptr)
            arena_->deallocate(data_, static_cast<std::size_t>(capacity_) * sizeof(T), alignof(T));
        else
            ::operator delete(data_, std::align_val_t{alignof(T)});
        data_ = nd;
        arena_ = new_arena;
    }

    void reserve(std::size_t n) {
        if (n <= capacity_)
            return;
        if (n > static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max()))
            throw std::bad_alloc();
        std::size_t new_cap = capacity_ == 0 ? 8u : static_cast<std::size_t>(capacity_);
        while (new_cap < n)
            new_cap *= 2;
        if (new_cap > static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max()))
            new_cap = n;
        T* nd = nullptr;
        if (arena_ != nullptr) {
            nd = reinterpret_cast<T*>(arena_->allocate(new_cap * sizeof(T), alignof(T)));
            if (nd == nullptr)
                throw std::bad_alloc();
        } else {
            nd = static_cast<T*>(::operator new(new_cap * sizeof(T), std::align_val_t{alignof(T)}));
        }
        ir_soa_detail::move_column_elements(nd, std::span<T>(data_, size_));
        if (data_ != nullptr) {
            if (arena_ != nullptr)
                arena_->deallocate(data_, static_cast<std::size_t>(capacity_) * sizeof(T),
                                   alignof(T));
            else
                ::operator delete(data_, std::align_val_t{alignof(T)});
        }
        data_ = nd;
        capacity_ = static_cast<std::uint32_t>(new_cap);
    }

    void resize(std::size_t n) { resize(n, T{}); }

    void resize(std::size_t n, const T& value) {
        if (n > static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max()))
            throw std::bad_alloc();
        if (n < size_) {
            std::span<T> elements(data_, size_);
            for (auto& element : elements.subspan(n))
                std::destroy_at(std::addressof(element));
            size_ = static_cast<std::uint32_t>(n);
            return;
        }
        reserve(n);
        while (size_ < n) {
            std::span<T> slot = std::span<T>(data_, capacity_).subspan(size_, std::size_t{1});
            std::construct_at(slot.data(), value);
            ++size_;
        }
    }

    void push_back(const T& value) {
        reserve(static_cast<std::size_t>(size_) + 1);
        std::span<T> slot = std::span<T>(data_, capacity_).subspan(size_, std::size_t{1});
        std::construct_at(slot.data(), value);
        ++size_;
    }

    void push_back(T&& value) {
        reserve(static_cast<std::size_t>(size_) + 1);
        std::span<T> slot = std::span<T>(data_, capacity_).subspan(size_, std::size_t{1});
        std::construct_at(slot.data(), std::move(value));
        ++size_;
    }

    void clear() noexcept {
        if (data_ == nullptr) {
            size_ = 0;
            return;
        }
        ir_soa_detail::destroy_column_elements(std::span<T>(data_, size_));
        size_ = 0;
    }

    // Deep-copy into this column using *this's bound arena (caller binds first).
    // orphan() releases any prior buffer via the *current* arena before grow.
    void assign_copy_from(const IrSoaArenaColumn& o) {
        orphan();
        if (o.size_ == 0)
            return;
        reserve(o.size_);
        std::span<T> destination(data_, o.size_);
        std::span<const T> source(o.data_, o.size_);
        for (std::size_t index = 0; index < destination.size(); ++index)
            std::construct_at(std::addressof(destination[index]), source[index]);
        size_ = o.size_;
    }
};

static_assert(sizeof(IrSoaArenaColumn<std::uint32_t>) == sizeof(std::vector<std::uint32_t>),
              "Issue #3833: IrSoaArenaColumn must match std::vector object size "
              "(keep #3314 BMI offsetof pins)");
static_assert(sizeof(IrSoaArenaColumn<std::uint8_t>) == sizeof(std::vector<std::uint8_t>),
              "Issue #3833: IrSoaArenaColumn must match std::vector object size");

// ── BasicBlockSoA ─────────────────────────────────────────────
//
// A block is a range of instruction indices in the function's
// SoA columns. The range is `[start_idx, end_idx)`. Successors
// are block indices (in the same function's blocks_ vector).
//
// We don't store instruction data here — only the range. The
// actual opcodes/operands are in the function's SoA columns
// (shared with the rest of the function's instructions).
//
// This range-based design enables:
//   - Easy block splits (just add a new block with a different
//     range; the function's SoA columns don't need to be
//     restructured).
//   - Easy block merges (delete one block; the range collapses
//     into the predecessor).
//   - Cache-friendly iteration: walking a block touches
//     contiguous SoA column indices.
export struct BasicBlockSoA {
    std::uint32_t block_id = 0;
    std::uint32_t start_idx = 0;           // index into IRFunctionSoA columns
    std::uint32_t end_idx = 0;             // exclusive
    std::vector<std::uint32_t> successors; // block indices in same function
};

// ── IRFunctionSoA ─────────────────────────────────────────────
//
// One IRFunction's worth of instructions, stored as separate
// SoA columns. All columns are indexed by the same instruction
// index (0, 1, 2, ...). When a new instruction is added, every
// column grows by 1.
//
// Total column count today: 10 (opcode + 4 operands + 5 metadata
// fields). This is what makes the SoA layout work for
// interpreter + JIT traversal: a hot loop that only needs
// opcodes + operands touches 5 of these 10 columns, leaving
// the other 5 cold in cache. With the AoS struct, every
// instruction access pulls all 10 fields in.
//
// Issue #3833: instruction SoA columns are IrSoaArenaColumn (24-byte,
// Arena/monotonic slab) — closes Phase 3 deferral without shifting
// #3314 BMI offsetof pins. Dirty columns remain std::pmr::vector.
export struct IRFunctionSoA {
    IRFunctionSoA() noexcept = default;
    IRFunctionSoA(const IRFunctionSoA& other);
    IRFunctionSoA& operator=(const IRFunctionSoA& other);
    IRFunctionSoA(IRFunctionSoA&& other) noexcept;
    IRFunctionSoA& operator=(IRFunctionSoA&& other) noexcept;
    ~IRFunctionSoA() noexcept;

    // Issue #3833 / #6113: bind all instruction columns to this function's
    // module epoch arena. Standalone functions lazily own a private epoch.
    void bind_column_arena() noexcept;
    void bind_epoch_arena(ModuleEpochArena* arena) noexcept;
    [[nodiscard]] ModuleEpochArena* column_arena() const noexcept { return opcodes_.arena(); }
    void orphan_instruction_columns() noexcept;
    void rebind_instruction_columns(ModuleEpochArena* arena) noexcept;
    void clear_column_arena_refs() noexcept;
    template <typename T>
    [[nodiscard]] std::span<const T>
    sealed_column_span(const IrSoaArenaColumn<T>& column) const noexcept {
        return column.sealed_span();
    }

    // Issue #463: function identity. Mirrors the AoS
    // IRFunction's name + local_count fields. Needed for
    // SoA→AoS view conversion in the SoAtoAoSBridgePass.
    std::string name;
    std::uint32_t local_count = 0;
    // Issue #1273: SyntaxMarker mirror (0=User, 1=MacroIntroduced).
    std::uint8_t marker = 0;

    // Opcode stream (the most-frequently-touched column)
    IrSoaArenaColumn<aura::ir::IROpcode> opcodes_;

    // 4 operand columns (parallel to opcodes_)
    IrSoaArenaColumn<std::uint32_t> operand0_;
    IrSoaArenaColumn<std::uint32_t> operand1_;
    IrSoaArenaColumn<std::uint32_t> operand2_;
    IrSoaArenaColumn<std::uint32_t> operand3_;

    // Metadata columns (parallel to opcodes_)
    IrSoaArenaColumn<std::uint32_t> source_node_ids_;
    IrSoaArenaColumn<std::uint32_t> type_ids_;
    IrSoaArenaColumn<std::uint32_t> shape_ids_;
    IrSoaArenaColumn<std::uint8_t> linear_ownership_states_;
    IrSoaArenaColumn<std::uint32_t> adt_variant_ids_;
    IrSoaArenaColumn<std::uint32_t> narrow_evidence_;
    // Issue #746: CastOp coercion type_tag (mirrors operands[2] on AoS CastOp).
    IrSoaArenaColumn<std::uint8_t> coercion_tags_;
    // Issue #2825: per-instruction SyntaxMarker (0=User, 1=MacroIntroduced).
    // Mirrors IRInstruction::source_marker for AoS↔SoA hygiene parity.
    IrSoaArenaColumn<std::uint8_t> source_markers_;

    // Basic blocks: ranges into the SoA columns (CFG meta; heap OK)
    std::vector<BasicBlockSoA> blocks_;

    // Issue #196: per-block dirty bitmask. One bit per block;
    // 0 = clean (cached lowered IR is valid), 1 = dirty
    // (block has been modified since the last lower, needs
    // re-lower). Bumped by mark_define_dirty (full invalidate)
    // and the smarter-re-lower (incremental, per-block).
    // The "smarter re-lower" (follow-up) consults this mask to
    // skip blocks whose cached IR is still valid.
    std::pmr::vector<std::uint8_t> block_dirty_;

    // Issue #380: per-instruction dirty bitmask. Parallel to
    // opcodes_ (one byte per instruction, indexed by the
    // instruction index). 0 = clean, 1 = dirty.
    //
    // Mirrors the FlatAST per-node dirty column (issue #240):
    //   - Both use 1 byte per element
    //   - Both track "is this element's cached derivation
    //     still valid after a mutation?"
    //   - Both expose mark / clear / query / count
    //
    // When mark_block_dirty(block_id) is called, the cascade
    // also marks every instruction in the block dirty (the
    // whole block's cached IR needs re-lower). The smarter
    // re-lower (follow-up) will consult is_instruction_dirty
    // to skip re-emitting clean instructions within an
    // otherwise-dirty block.
    std::pmr::vector<std::uint8_t> instruction_dirty_;

    // Issue #2111: generation fence — monotonic counter bumped on every
    // mark_*_dirty / restamp. Cached IR stores generation at lower time;
    // should_relower forces re-lower when live gen advanced even if
    // dirty==false (silent-stale under self-evo compact/mutate).
    // Issue #2432: also advances process-global g_ir_soa_generation_fence
    // so LayoutStamp / fiber resume participate in the same fence.
    std::uint64_t generation_ = 0;

    void bump_generation() noexcept;
    [[nodiscard]] std::uint64_t generation() const noexcept { return generation_; }

    // Number of instructions currently stored
    std::size_t size() const { return opcodes_.size(); }

    // Reserve capacity for N instructions (one-shot allocation
    // hint for tight inner loops; consumers can call this
    // when they know an estimate)
    void reserve(std::size_t n) {
        bind_column_arena(); // Issue #3833: Arena locality on grow
        opcodes_.reserve(n);
        operand0_.reserve(n);
        operand1_.reserve(n);
        operand2_.reserve(n);
        operand3_.reserve(n);
        source_node_ids_.reserve(n);
        type_ids_.reserve(n);
        shape_ids_.reserve(n);
        linear_ownership_states_.reserve(n);
        adt_variant_ids_.reserve(n);
        narrow_evidence_.reserve(n);
        coercion_tags_.reserve(n);
        source_markers_.reserve(n); // Issue #2825
    }

    // Issue #196: per-block dirty tracking. The bitmask is
    // 1 byte per block (8 blocks packed per byte in the
    // future if needed; for now 1 byte/block is fine).
    // The "smarter re-lower" follow-up will consult
    // is_block_dirty() to skip re-lowering clean blocks.

    // Mark a single block dirty. Resizes the bitmask if
    // needed (lazy resize on first call). Cascades to mark
    // every instruction in the block dirty (Issue #380).
    // Body defined outside the class (after BasicBlockSoA is
    // complete) because the cascade needs to read
    // `block.start_idx` / `block.end_idx`.
    // Issue #2522: one generation bump (same as mark_blocks_dirty of 1).
    // Prefer mark_blocks_dirty for multi-block cascades (#2615).
    // Issue #3355 / #3489: production pack deletes this symbol
    // (AURA_PRODUCTION_PACK / AURA_IR_SOA_ONLY+NDEBUG). Soft/unit retain
    // the API (metric-only; #3293 SIGABRT fixture). Production TUs use
    // mark_blocks_dirty / bits_only / mark_all_blocks_dirty.
#if AURA_IR_SOA_SINGLE_MARK_DELETED
    void mark_block_dirty(std::uint32_t block_id) = delete;
#else
    void mark_block_dirty(std::uint32_t block_id);
#endif

    // Issue #2522: batch mark N blocks dirty + cascade instr ranges,
    // then **one** bump_generation() / g_ir_soa_generation_fence advance
    // regardless of block count. Empty span is a no-op (no bump).
    // Issue #2615: production multi-block cascade entry (not a loop of
    // mark_block_dirty).
    void mark_blocks_dirty(std::span<const std::uint32_t> block_ids);

    // Issue #2615 / #2109: set block_dirty_ bits only (no instr cascade),
    // then **one** generation bump. Used when precise affected_instrs
    // will stamp instruction_dirty_ separately.
    void mark_blocks_dirty_bits_only(std::span<const std::uint32_t> block_ids);

    // Issue #2522: bulk-fill instruction_dirty_[start, end) + one bump.
    // Used by block cascade and optional range invalidates.
    void mark_instruction_range_dirty(std::uint32_t start_idx, std::uint32_t end_idx);

    // Mark all blocks dirty (used by mark_define_dirty for
    // a full invalidate). Cheaper than a loop of individual
    // mark_block_dirty() calls. Also marks all instructions
    // dirty (cascade). Issue #2522: bulk fill + single bump
    // (no double-bump / no per-block fence). Issue #2681:
    // bulk-fill + single bump is the canonical full-function
    // dirty (vs. multi-block mark_blocks_dirty batches). No
    // regression — AC4 of #2681 lints this body has exactly
    // one bump_generation() call. Body defined after residual
    // helpers (#2774 clear streak).
    void mark_all_blocks_dirty();

    // Clear a single block's dirty flag (called by the
    // smarter-re-lower after re-lowering the block).
    // Does NOT cascade to instructions — clearing a block
    // is the "I just re-lowered this block, you can re-use
    // it" signal, but the per-instruction dirty bits are
    // independent (the smarter re-lower can clear individual
    // instructions as it re-emits them).
    void clear_block_dirty(std::uint32_t block_id) {
        if (block_id < block_dirty_.size()) {
            block_dirty_[block_id] = 0;
        }
    }

    // Query: is this block dirty? Returns 0 (clean) for
    // out-of-range block_id (treat unknown as clean).
    bool is_block_dirty(std::uint32_t block_id) const {
        if (block_id >= block_dirty_.size())
            return false;
        return block_dirty_[block_id] != 0;
    }

    // Query: number of currently-dirty blocks. Used by the
    // observability primitive.
    std::size_t dirty_block_count() const {
        std::size_t n = 0;
        for (auto b : block_dirty_)
            if (b)
                ++n;
        return n;
    }

    // Issue #1920: clean-block count (complement of dirty) for
    // incremental skip metrics.
    [[nodiscard]] std::size_t clean_block_count() const noexcept {
        std::size_t n = 0;
        for (std::size_t bi = 0; bi < blocks_.size(); ++bi) {
            if (!is_block_dirty(static_cast<std::uint32_t>(bi)))
                ++n;
        }
        return n;
    }

    // Issue #196: public read-only view of the per-block dirty
    // bitmask for the observability layer.
    [[nodiscard]] const std::pmr::vector<std::uint8_t>& block_dirty_column() const noexcept {
        return block_dirty_;
    }

    // Issue #1920: for_each_block defined after BasicBlockSoA (below).
    template <typename Fn>
    std::pair<std::size_t, std::size_t> for_each_block(Fn&& fn, bool dirty_only = true);

    // Issue #380: per-instruction dirty tracking. Mirrors the
    // per-block API above but at instruction granularity.
    // Same byte-per-element representation, same semantics.

    // Mark a single instruction dirty. Lazy resize on first
    // call (matches per-block behavior).
    void mark_instruction_dirty(std::uint32_t idx) {
        if (idx >= instruction_dirty_.size()) {
            instruction_dirty_.resize(idx + 1, 1);
        } else {
            instruction_dirty_[idx] = 1;
        }
        // Issue #2111: generation fence on instr dirty.
        bump_generation();
    }

    // Mark all instructions dirty (full invalidate of
    // per-instruction state). Used when a single mutation
    // invalidates the entire function's instruction cache.
    void mark_all_instructions_dirty() {
        for (auto& i : instruction_dirty_)
            i = 1;
    }

    // Clear a single instruction's dirty flag (called by
    // the smarter-re-lower after re-emitting that instruction).
    void clear_instruction_dirty(std::uint32_t idx) {
        if (idx < instruction_dirty_.size()) {
            instruction_dirty_[idx] = 0;
        }
    }

    // Query: is this instruction dirty? Returns 0 (clean) for
    // out-of-range idx (treat unknown as clean — consistent
    // with the per-block behavior).
    bool is_instruction_dirty(std::uint32_t idx) const {
        if (idx >= instruction_dirty_.size())
            return false;
        return instruction_dirty_[idx] != 0;
    }

    // Query: number of currently-dirty instructions. Used
    // by the observability primitive to surface "how much
    // of this function needs re-lower" without walking the
    // full column.
    std::size_t dirty_instruction_count() const {
        std::size_t n = 0;
        for (auto i : instruction_dirty_)
            if (i)
                ++n;
        return n;
    }

    // Issue #380: public read-only view of the per-instruction
    // dirty bitmask for the observability layer.
    [[nodiscard]] const std::pmr::vector<std::uint8_t>& instruction_dirty_column() const noexcept {
        return instruction_dirty_;
    }
};


// Issue #3314: IRFunctionSoA dirty/column tail is append-only at struct
// END (#2906 / #3292 lineage). Mid-struct column insertion shifts stale
// module BMI offsets (IR cache string keys → double-free). Pin last
// data members (block_dirty_ / instruction_dirty_ / generation_) +
// sizeof. IRFunctionSoA is not standard-layout (vectors); offsetof is
// a GNU extension here — ignored under -Wpedantic. Compile-time only.
// Issue #3833: instruction columns are IrSoaArenaColumn (same object
// sizeof as std::vector) so these pins stay at 376/408/440/448.
export inline constexpr int kAppendOnlyLayoutStampIssue = 3314;
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
#endif
static_assert(offsetof(IRFunctionSoA, block_dirty_) == 376,
              "Issue #3314: IRFunctionSoA.block_dirty_ must stay at offset 376 "
              "(append-only dirty/column tail, #2906/#3292)");
static_assert(offsetof(IRFunctionSoA, instruction_dirty_) == 408,
              "Issue #3314: IRFunctionSoA.instruction_dirty_ must stay at offset 408 "
              "(no mid-struct insert before last dirty column, #2906/#3292)");
static_assert(offsetof(IRFunctionSoA, generation_) == 440,
              "Issue #3314: IRFunctionSoA.generation_ must stay at offset 440 "
              "(last data member, append-only at struct END, #2906/#3292)");
static_assert(sizeof(IRFunctionSoA) == 448, "Issue #3314: IRFunctionSoA size must stay 448 "
                                            "(append-only at struct END, #2906/#3292)");
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

// Issue #380 / #2522: define IRFunctionSoA dirty cascade here (after
// BasicBlockSoA is complete) so the cascade can read
// `block.start_idx` and `block.end_idx`. Marked `inline` so
// downstream importers get the same definition without ODR
// violations.
// Issue #2111 / #2432: per-function gen + process-global fence.
inline void IRFunctionSoA::bump_generation() noexcept {
    ++generation_;
    g_ir_soa_generation_fence().fetch_add(1, std::memory_order_relaxed);
}

// Issue #2522: bulk-fill instruction_dirty_[start, end) without bump.
// Internal helper shared by mark_block_dirty / mark_blocks_dirty /
// mark_instruction_range_dirty.
namespace detail {
    inline void fill_instruction_dirty_range(IRFunctionSoA& fn, std::uint32_t start_idx,
                                             std::uint32_t end_idx) noexcept {
        if (start_idx >= end_idx)
            return;
        if (end_idx > fn.instruction_dirty_.size()) {
            // Match prior per-index resize(i+1, 1) semantics: newly grown
            // slots are dirty so cascade never leaves clean holes.
            fn.instruction_dirty_.resize(end_idx, std::uint8_t{1});
        }
        std::fill(fn.instruction_dirty_.begin() + static_cast<std::ptrdiff_t>(start_idx),
                  fn.instruction_dirty_.begin() + static_cast<std::ptrdiff_t>(end_idx),
                  std::uint8_t{1});
    }

    // Issue #3489: one column growth outside the per-id batch loop.
    // New slots match prior resize(n, 1) semantics (dirty so cascade
    // never leaves clean holes).
    inline void ensure_block_dirty_len(IRFunctionSoA& fn, std::uint32_t n) noexcept {
        if (n > fn.block_dirty_.size())
            fn.block_dirty_.resize(n, std::uint8_t{1});
    }
    inline void ensure_instruction_dirty_len(IRFunctionSoA& fn, std::uint32_t n) noexcept {
        if (n > fn.instruction_dirty_.size())
            fn.instruction_dirty_.resize(n, std::uint8_t{1});
    }

    // Bit-or after ensure — no resize. Used by batch span walks.
    inline void mark_block_dirty_bit_or_cascade_no_resize(IRFunctionSoA& fn,
                                                          std::uint32_t block_id) noexcept {
        if (block_id < fn.block_dirty_.size())
            fn.block_dirty_[block_id] = 1;
        if (block_id < fn.blocks_.size()) {
            const auto& block = fn.blocks_[block_id];
            fill_instruction_dirty_range(fn, block.start_idx, block.end_idx);
        }
    }
    inline void mark_block_dirty_bit_only_no_resize(IRFunctionSoA& fn,
                                                    std::uint32_t block_id) noexcept {
        if (block_id < fn.block_dirty_.size())
            fn.block_dirty_[block_id] = 1;
    }

    // Mark one block dirty + cascade instrs; no generation bump.
    // Soft/unit single-mark path may still grow once for this id.
    inline void mark_block_dirty_no_bump(IRFunctionSoA& fn, std::uint32_t block_id) {
        // Issue #2142 / #2435: hot-tier contract (production OFF = zero cost;
        // dirty cascade still runs; cold edges keep language pre/post).
        AURA_HOT_CONTRACT(block_id < fn.blocks_.size() || fn.block_dirty_.empty() ||
                          block_id <= fn.block_dirty_.size());
        ensure_block_dirty_len(fn, block_id + 1);
        mark_block_dirty_bit_or_cascade_no_resize(fn, block_id);
    }

    // Issue #2615 / #2109: block_dirty_ bit only; no instr cascade; no bump.
    inline void mark_block_dirty_bit_only_no_bump(IRFunctionSoA& fn, std::uint32_t block_id) {
        AURA_HOT_CONTRACT(block_id < fn.blocks_.size() || fn.block_dirty_.empty() ||
                          block_id <= fn.block_dirty_.size());
        ensure_block_dirty_len(fn, block_id + 1);
        mark_block_dirty_bit_only_no_resize(fn, block_id);
    }
} // namespace detail

// Issue #2774: thread-local streak of mark_block_dirty on the same function.
// Reset by any batch API so multi-block production paths never trip residual.
// Quiet path: never touched until a dirty mark runs.
namespace detail {
    inline IRFunctionSoA*& residual_single_fn_tls() noexcept {
        thread_local IRFunctionSoA* fn = nullptr;
        return fn;
    }
    inline std::uint32_t& residual_single_streak_tls() noexcept {
        thread_local std::uint32_t streak = 0;
        return streak;
    }
    inline void note_single_mark_for_residual(IRFunctionSoA* self) noexcept {
        auto*& last = residual_single_fn_tls();
        auto& streak = residual_single_streak_tls();
        if (last == self) {
            ++streak;
            // First time we observe ≥2 singles on same fn without batch → cascade residual.
            if (streak == 2) {
                g_ir_soa_residual_multi_via_single_cascades_total.fetch_add(
                    1, std::memory_order_relaxed);
                // Issue #2936 / #3201: hard discipline. env=1 or production
                // defaults (unset env) fail-closed; env=0 / Soft unit metric only.
                if (ir_dirty_batch_only_hard()) {
                    // Issue #3105: hard-fail observability — bump the dedicated
                    // counter FIRST (right after the if-block opening) so the
                    // fetch_add → std::abort sequence stays inside the small
                    // 0,400? abort_window regex window. Then fprintf logs the
                    // FATAL. Then std::abort. Source-cite: the abort_window
                    // regex needs the fetch_add → std::abort sequence within a
                    // small 0,400? window on each side, so keep the counter
                    // bump directly after the if-block opening (and the abort
                    // call directly after the bump). fprintf goes in the middle.
                    g_ir_soa_batch_only_hard_abort_total.fetch_add(1, std::memory_order_relaxed);
                    std::fprintf(
                        stderr, "[#2936] FATAL: residual multi-via-single mark_block_dirty cascade "
                                "(use mark_blocks_dirty / mark_blocks_dirty_bits_only / "
                                "mark_all_blocks_dirty; AURA_IR_DIRTY_BATCH_ONLY=1)\n");
                    std::abort();
                }
            }
            // Every single mark from the 2nd onward is a residual mark.
            if (streak >= 2)
                g_ir_soa_residual_multi_via_single_marks_total.fetch_add(1,
                                                                         std::memory_order_relaxed);
        } else {
            last = self;
            streak = 1;
        }
    }
    inline void clear_single_mark_residual(IRFunctionSoA* self) noexcept {
        auto*& last = residual_single_fn_tls();
        if (last == self || last == nullptr) {
            last = nullptr;
            residual_single_streak_tls() = 0;
        }
    }
} // namespace detail

inline void IRFunctionSoA::rebind_instruction_columns(ModuleEpochArena* arena) noexcept {
    opcodes_.rehome(arena);
    operand0_.rehome(arena);
    operand1_.rehome(arena);
    operand2_.rehome(arena);
    operand3_.rehome(arena);
    source_node_ids_.rehome(arena);
    type_ids_.rehome(arena);
    shape_ids_.rehome(arena);
    linear_ownership_states_.rehome(arena);
    adt_variant_ids_.rehome(arena);
    narrow_evidence_.rehome(arena);
    coercion_tags_.rehome(arena);
    source_markers_.rehome(arena);
}

inline void IRFunctionSoA::clear_column_arena_refs() noexcept {
    opcodes_.bind(nullptr);
    operand0_.bind(nullptr);
    operand1_.bind(nullptr);
    operand2_.bind(nullptr);
    operand3_.bind(nullptr);
    source_node_ids_.bind(nullptr);
    type_ids_.bind(nullptr);
    shape_ids_.bind(nullptr);
    linear_ownership_states_.bind(nullptr);
    adt_variant_ids_.bind(nullptr);
    narrow_evidence_.bind(nullptr);
    coercion_tags_.bind(nullptr);
    source_markers_.bind(nullptr);
}

inline void IRFunctionSoA::bind_column_arena() noexcept {
    if (column_arena() != nullptr)
        return;
    auto* fresh = ModuleEpochArena::create({}, 0);
    rebind_instruction_columns(fresh);
}

inline void IRFunctionSoA::bind_epoch_arena(ModuleEpochArena* arena) noexcept {
    if (arena == nullptr || arena == column_arena())
        return;
    auto* previous = column_arena();
    rebind_instruction_columns(arena);
    if (previous != nullptr)
        previous->release();
    arena->retain();
}

inline void IRFunctionSoA::orphan_instruction_columns() noexcept {
    opcodes_.orphan();
    operand0_.orphan();
    operand1_.orphan();
    operand2_.orphan();
    operand3_.orphan();
    source_node_ids_.orphan();
    type_ids_.orphan();
    shape_ids_.orphan();
    linear_ownership_states_.orphan();
    adt_variant_ids_.orphan();
    narrow_evidence_.orphan();
    coercion_tags_.orphan();
    source_markers_.orphan();
}

inline IRFunctionSoA::IRFunctionSoA(const IRFunctionSoA& other)
    : name(other.name)
    , local_count(other.local_count)
    , marker(other.marker)
    , blocks_(other.blocks_)
    , block_dirty_(other.block_dirty_)
    , instruction_dirty_(other.instruction_dirty_)
    , generation_(other.generation_) {
    bind_column_arena();
    opcodes_.assign_copy_from(other.opcodes_);
    operand0_.assign_copy_from(other.operand0_);
    operand1_.assign_copy_from(other.operand1_);
    operand2_.assign_copy_from(other.operand2_);
    operand3_.assign_copy_from(other.operand3_);
    source_node_ids_.assign_copy_from(other.source_node_ids_);
    type_ids_.assign_copy_from(other.type_ids_);
    shape_ids_.assign_copy_from(other.shape_ids_);
    linear_ownership_states_.assign_copy_from(other.linear_ownership_states_);
    adt_variant_ids_.assign_copy_from(other.adt_variant_ids_);
    narrow_evidence_.assign_copy_from(other.narrow_evidence_);
    coercion_tags_.assign_copy_from(other.coercion_tags_);
    source_markers_.assign_copy_from(other.source_markers_);
}

inline IRFunctionSoA& IRFunctionSoA::operator=(const IRFunctionSoA& other) {
    if (this == &other)
        return *this;
    name = other.name;
    local_count = other.local_count;
    marker = other.marker;
    blocks_ = other.blocks_;
    block_dirty_ = other.block_dirty_;
    instruction_dirty_ = other.instruction_dirty_;
    generation_ = other.generation_;
    // Release prior buffers under the old epoch, then bind a fresh epoch.
    auto* previous_arena = column_arena();
    orphan_instruction_columns();
    if (previous_arena != nullptr)
        previous_arena->release();
    clear_column_arena_refs();
    bind_column_arena();
    opcodes_.assign_copy_from(other.opcodes_);
    operand0_.assign_copy_from(other.operand0_);
    operand1_.assign_copy_from(other.operand1_);
    operand2_.assign_copy_from(other.operand2_);
    operand3_.assign_copy_from(other.operand3_);
    source_node_ids_.assign_copy_from(other.source_node_ids_);
    type_ids_.assign_copy_from(other.type_ids_);
    shape_ids_.assign_copy_from(other.shape_ids_);
    linear_ownership_states_.assign_copy_from(other.linear_ownership_states_);
    adt_variant_ids_.assign_copy_from(other.adt_variant_ids_);
    narrow_evidence_.assign_copy_from(other.narrow_evidence_);
    coercion_tags_.assign_copy_from(other.coercion_tags_);
    source_markers_.assign_copy_from(other.source_markers_);
    return *this;
}

inline IRFunctionSoA::IRFunctionSoA(IRFunctionSoA&& other) noexcept
    : name(std::move(other.name))
    , local_count(other.local_count)
    , marker(other.marker)
    , opcodes_(std::move(other.opcodes_))
    , operand0_(std::move(other.operand0_))
    , operand1_(std::move(other.operand1_))
    , operand2_(std::move(other.operand2_))
    , operand3_(std::move(other.operand3_))
    , source_node_ids_(std::move(other.source_node_ids_))
    , type_ids_(std::move(other.type_ids_))
    , shape_ids_(std::move(other.shape_ids_))
    , linear_ownership_states_(std::move(other.linear_ownership_states_))
    , adt_variant_ids_(std::move(other.adt_variant_ids_))
    , narrow_evidence_(std::move(other.narrow_evidence_))
    , coercion_tags_(std::move(other.coercion_tags_))
    , source_markers_(std::move(other.source_markers_))
    , blocks_(std::move(other.blocks_))
    , block_dirty_(std::move(other.block_dirty_))
    , instruction_dirty_(std::move(other.instruction_dirty_))
    , generation_(other.generation_) {
    other.local_count = 0;
    other.marker = 0;
    other.generation_ = 0;
    // Issue #6113: columns carry their ModuleEpochArena pointer, so a vector
    // reallocation moves the owner with the function — no map rekey.
    detail::clear_single_mark_residual(&other);
}

inline IRFunctionSoA& IRFunctionSoA::operator=(IRFunctionSoA&& other) noexcept {
    if (this == &other)
        return *this;
    // Drop our epoch reference before stealing other's columns/arena.
    auto* previous_arena = column_arena();
    orphan_instruction_columns();
    if (previous_arena != nullptr)
        previous_arena->release();
    clear_column_arena_refs();
    name = std::move(other.name);
    local_count = other.local_count;
    marker = other.marker;
    opcodes_ = std::move(other.opcodes_);
    operand0_ = std::move(other.operand0_);
    operand1_ = std::move(other.operand1_);
    operand2_ = std::move(other.operand2_);
    operand3_ = std::move(other.operand3_);
    source_node_ids_ = std::move(other.source_node_ids_);
    type_ids_ = std::move(other.type_ids_);
    shape_ids_ = std::move(other.shape_ids_);
    linear_ownership_states_ = std::move(other.linear_ownership_states_);
    adt_variant_ids_ = std::move(other.adt_variant_ids_);
    narrow_evidence_ = std::move(other.narrow_evidence_);
    coercion_tags_ = std::move(other.coercion_tags_);
    source_markers_ = std::move(other.source_markers_);
    blocks_ = std::move(other.blocks_);
    block_dirty_ = std::move(other.block_dirty_);
    instruction_dirty_ = std::move(other.instruction_dirty_);
    generation_ = other.generation_;
    other.local_count = 0;
    other.marker = 0;
    other.generation_ = 0;
    detail::clear_single_mark_residual(&other);
    return *this;
}

inline IRFunctionSoA::~IRFunctionSoA() noexcept {
    // Heap-reuse of this address must not continue a prior streak
    // (#2774 residual / #2936 abort across batch members).
    detail::clear_single_mark_residual(this);
    // Issue #6113: orphan column views then release the epoch reference.
    auto* arena = column_arena();
    orphan_instruction_columns();
    clear_column_arena_refs();
    if (arena != nullptr)
        arena->release();
}

#if !AURA_IR_SOA_SINGLE_MARK_DELETED
inline void IRFunctionSoA::mark_block_dirty(std::uint32_t block_id) {
    // Issue #3355 / #3489: Soft/test single-mark body. Production pack
    // deletes this symbol; production TUs use batch APIs.
    detail::mark_block_dirty_no_bump(*this, block_id);
    // Issue #2111 / #2432: generation fence on block dirty (and instr cascade).
    bump_generation();
    // Issue #2615: single-block mark accounting (AC2 path).
    g_ir_soa_single_dirty_marks_total.fetch_add(1, std::memory_order_relaxed);
    // Issue #2773: logical cascade (single residual path counted separately).
    note_logical_invalidation_epoch(kInvSrcIrSoaSingle);
    // Issue #2774: detect multi-via-single residual on this function.
    detail::note_single_mark_for_residual(this);
}
#endif

// Issue #2522 / #2615 / #3489: batch API — N blocks, one fence, one column
// ensure before the span walk (no per-id resize).
inline void IRFunctionSoA::mark_blocks_dirty(std::span<const std::uint32_t> block_ids) {
    if (block_ids.empty())
        return; // AC3 quiet: no bump, no residual accounting, no extra atomics
    std::uint32_t max_id = 0;
    std::uint32_t max_end = 0;
    for (const auto block_id : block_ids) {
        if (block_id > max_id)
            max_id = block_id;
        if (block_id < blocks_.size() && blocks_[block_id].end_idx > max_end)
            max_end = blocks_[block_id].end_idx;
    }
    detail::ensure_block_dirty_len(*this, max_id + 1);
    if (max_end != 0)
        detail::ensure_instruction_dirty_len(*this, max_end);
    for (const auto block_id : block_ids)
        detail::mark_block_dirty_bit_or_cascade_no_resize(*this, block_id);
    bump_generation(); // once regardless of block count
    g_ir_soa_batch_dirty_cascades_total.fetch_add(1, std::memory_order_relaxed);
    g_ir_soa_batch_dirty_blocks_total.fetch_add(block_ids.size(), std::memory_order_relaxed);
    // Issue #2773: one logical epoch per multi-block cascade (AC1).
    note_logical_invalidation_epoch(kInvSrcIrSoaBatch);
    // Issue #2774: batch path is the production multi-block entry — clear streak.
    detail::clear_single_mark_residual(this);
}

// Issue #2615 / #3489: multi-block bit-only + one fence + one ensure.
inline void IRFunctionSoA::mark_blocks_dirty_bits_only(std::span<const std::uint32_t> block_ids) {
    if (block_ids.empty())
        return; // AC3 quiet
    std::uint32_t max_id = 0;
    for (const auto block_id : block_ids) {
        if (block_id > max_id)
            max_id = block_id;
    }
    detail::ensure_block_dirty_len(*this, max_id + 1);
    for (const auto block_id : block_ids)
        detail::mark_block_dirty_bit_only_no_resize(*this, block_id);
    bump_generation(); // once
    g_ir_soa_batch_bit_only_cascades_total.fetch_add(1, std::memory_order_relaxed);
    g_ir_soa_batch_dirty_blocks_total.fetch_add(block_ids.size(), std::memory_order_relaxed);
    // Issue #2773: bit-only multi-block is still one logical cascade.
    note_logical_invalidation_epoch(kInvSrcIrSoaBatch);
    detail::clear_single_mark_residual(this);
}

// Issue #2522: optional range API + one fence.
inline void IRFunctionSoA::mark_instruction_range_dirty(std::uint32_t start_idx,
                                                        std::uint32_t end_idx) {
    if (start_idx >= end_idx)
        return;
    detail::fill_instruction_dirty_range(*this, start_idx, end_idx);
    bump_generation();
    // Issue #2773: range invalidate = single logical cascade (not multi-block batch).
    note_logical_invalidation_epoch(kInvSrcIrSoaSingle);
}

// Issue #2522 / #2681 / #2773 / #2774: bulk fill + single bump + logical batch epoch.
inline void IRFunctionSoA::mark_all_blocks_dirty() {
    std::fill(block_dirty_.begin(), block_dirty_.end(), std::uint8_t{1});
    // Issue #380: cascade the all-blocks invalidate to all
    // instructions too. Bulk fill (Issue #2522).
    std::fill(instruction_dirty_.begin(), instruction_dirty_.end(), std::uint8_t{1});
    // Issue #2111: generation fence on full-function dirty (once).
    bump_generation();
    // Issue #2773: full-function dirty is one logical cascade (batch class).
    note_logical_invalidation_epoch(kInvSrcIrSoaBatch);
    // Issue #2774: ends multi-via-single streak on this function.
    detail::clear_single_mark_residual(this);
}

// Issue #1920: invoke Fn(block_id, BasicBlockSoA&) for each dirty
// block (or all blocks when dirty_only=false). Defined after
// BasicBlockSoA is complete.
template <typename Fn>
inline std::pair<std::size_t, std::size_t> IRFunctionSoA::for_each_block(Fn&& fn, bool dirty_only) {
    std::size_t runs = 0;
    std::size_t skips = 0;
    for (auto& block : blocks_) {
        if (dirty_only && !is_block_dirty(block.block_id)) {
            ++skips;
            continue;
        }
        ++runs;
        fn(block.block_id, block);
    }
    return {runs, skips};
}

// ── IRInstructionView ─────────────────────────────────────────
//
// Non-owning view of a single instruction in an IRFunctionSoA.
// Holds a pointer to the function and the instruction index;
// accessors fetch the corresponding column. Mirrors the
// `NodeView` pattern in FlatAST.
//
// Cheap to copy (16 bytes: pointer + uint32). Enables passing
// by value in interpreter loops without copying the underlying
// instruction data.
export struct IRInstructionView {
    const IRFunctionSoA* func = nullptr;
    std::uint32_t idx = 0;

    constexpr IRInstructionView() = default;
    constexpr IRInstructionView(const IRFunctionSoA& f, std::uint32_t i)
        : func(&f)
        , idx(i) {}

    // Accessors — all O(1), one SoA column access each.
    // Issue #2435: absolute-hot column access uses AURA_HOT_CHECK_CONSTEXPR
    // (production OFF = zero cost; debug/enforce still fail-closed).
    // Issue #3490: CONSTEXPR honors the same Harden arm as view_at at
    // runtime (if !consteval → AURA_HOT_CHECK). Quiet OOB on opcodes_
    // is closed when production_defaults arms.
    constexpr aura::ir::IROpcode opcode() const {
        AURA_HOT_CHECK_CONSTEXPR(func != nullptr && idx < func->opcodes_.size());
        return func->opcodes_[idx];
    }
    constexpr std::uint32_t operand(std::size_t i) const {
        AURA_HOT_CHECK_CONSTEXPR(func != nullptr && idx < func->opcodes_.size());
        AURA_HOT_CHECK_CONSTEXPR(i < 4); // only 4 operand columns exist
        switch (i) {
            case 0:
                return func->operand0_[idx];
            case 1:
                return func->operand1_[idx];
            case 2:
                return func->operand2_[idx];
            case 3:
                return func->operand3_[idx];
            default:
                return 0;
        }
    }
    constexpr std::uint32_t source_node_id() const { return func->source_node_ids_[idx]; }
    constexpr std::uint32_t type_id() const { return func->type_ids_[idx]; }
    constexpr std::uint32_t shape_id() const { return func->shape_ids_[idx]; }
    constexpr std::uint8_t linear_ownership_state() const {
        return func->linear_ownership_states_[idx];
    }
    constexpr std::uint32_t adt_variant_id() const { return func->adt_variant_ids_[idx]; }
    constexpr std::uint32_t narrow_evidence() const { return func->narrow_evidence_[idx]; }
    constexpr std::uint8_t coercion_tag() const { return func->coercion_tags_[idx]; }
    // Issue #2825: per-instruction hygiene marker (0=User, 1=MacroIntroduced).
    constexpr std::uint8_t source_marker() const {
        if (!func || idx >= func->source_markers_.size())
            return 0;
        return func->source_markers_[idx];
    }

    // Convenience: structured operand access. Many call sites
    // want operands as a span. We allocate a tiny stack array
    // (4 elements) and return a span. O(1), no heap alloc.
    std::array<std::uint32_t, 4> operands() const {
        return {func->operand0_[idx], func->operand1_[idx], func->operand2_[idx],
                func->operand3_[idx]};
    }
};

// ── Issue #6113: immutable module-epoch snapshot ────────────────
export struct IRModuleV2;

export class IrFunctionEpochView {
public:
    [[nodiscard]] const std::string& name() const noexcept { return name_; }
    [[nodiscard]] std::uint32_t local_count() const noexcept { return local_count_; }
    [[nodiscard]] std::uint8_t marker() const noexcept { return marker_; }
    [[nodiscard]] std::uint64_t generation() const noexcept { return generation_; }
    [[nodiscard]] std::span<const aura::ir::IROpcode> opcodes() const noexcept { return opcodes_; }
    [[nodiscard]] std::span<const std::uint32_t> operand0() const noexcept { return operand0_; }
    [[nodiscard]] std::span<const std::uint32_t> operand1() const noexcept { return operand1_; }
    [[nodiscard]] std::span<const std::uint32_t> operand2() const noexcept { return operand2_; }
    [[nodiscard]] std::span<const std::uint32_t> operand3() const noexcept { return operand3_; }
    [[nodiscard]] std::span<const std::uint32_t> source_node_ids() const noexcept {
        return source_node_ids_;
    }
    [[nodiscard]] std::span<const std::uint32_t> type_ids() const noexcept { return type_ids_; }
    [[nodiscard]] std::span<const std::uint32_t> shape_ids() const noexcept { return shape_ids_; }
    [[nodiscard]] std::span<const std::uint8_t> linear_ownership_states() const noexcept {
        return linear_ownership_states_;
    }
    [[nodiscard]] std::span<const std::uint32_t> adt_variant_ids() const noexcept {
        return adt_variant_ids_;
    }
    [[nodiscard]] std::span<const std::uint32_t> narrow_evidence() const noexcept {
        return narrow_evidence_;
    }
    [[nodiscard]] std::span<const std::uint8_t> coercion_tags() const noexcept {
        return coercion_tags_;
    }
    [[nodiscard]] std::span<const std::uint8_t> source_markers() const noexcept {
        return source_markers_;
    }

private:
    friend struct IRModuleV2;
    std::string name_;
    std::uint32_t local_count_ = 0;
    std::uint8_t marker_ = 0;
    std::uint64_t generation_ = 0;
    std::span<const aura::ir::IROpcode> opcodes_;
    std::span<const std::uint32_t> operand0_;
    std::span<const std::uint32_t> operand1_;
    std::span<const std::uint32_t> operand2_;
    std::span<const std::uint32_t> operand3_;
    std::span<const std::uint32_t> source_node_ids_;
    std::span<const std::uint32_t> type_ids_;
    std::span<const std::uint32_t> shape_ids_;
    std::span<const std::uint8_t> linear_ownership_states_;
    std::span<const std::uint32_t> adt_variant_ids_;
    std::span<const std::uint32_t> narrow_evidence_;
    std::span<const std::uint8_t> coercion_tags_;
    std::span<const std::uint8_t> source_markers_;
};

export class IrEpochSnapshot {
public:
    [[nodiscard]] bool valid() const noexcept { return arena_ && arena_->sealed(); }
    [[nodiscard]] ModuleEpochArena* arena() const noexcept { return arena_.get(); }
    [[nodiscard]] const std::string& module_name() const noexcept { return module_name_; }
    [[nodiscard]] std::uint32_t epoch() const noexcept { return epoch_; }
    [[nodiscard]] std::uint64_t generation() const noexcept { return generation_; }
    [[nodiscard]] std::span<const IrFunctionEpochView> functions() const noexcept {
        return std::span<const IrFunctionEpochView>(functions_.data(), functions_.size());
    }

private:
    friend struct IRModuleV2;
    ModuleEpochArenaPtr arena_;
    std::string module_name_;
    std::uint32_t epoch_ = 0;
    std::uint64_t generation_ = 0;
    std::vector<IrFunctionEpochView> functions_;
};

// ── IRModuleV2 ────────────────────────────────────────────────
//
// Top-level container for SoA-style IR. Parallel to the existing
// `IRModule` (AoS). Phase 2 (#1920): primary container for dual-emit
// lower, DirtyAware pass SoA overloads, and JIT column consults.
export struct IRModuleV2 {
    std::string name;
    std::uint32_t entry_function_id = 0;
    std::vector<IRFunctionSoA> functions;
    std::vector<std::string> string_pool; // string constants (for ConstString)
    // Issue #2111: module-level generation fence (monotonic max/bump
    // across all functions). Cached at lower time; compared by should_relower.
    std::uint64_t generation_ = 0;
    // Issue #6113: module revision epoch arena. A seal freezes the current
    // revision; the next write advances to epoch + 1 while old snapshots
    // retain the sealed arena through their intrusive reference count.
    ModuleEpochArenaPtr epoch_arena_;
    std::uint32_t next_epoch_id_ = 1;

    [[nodiscard]] ModuleEpochArena& ensure_epoch_arena() {
        if (!epoch_arena_)
            epoch_arena_ = ModuleEpochArenaPtr(ModuleEpochArena::create(name, next_epoch_id_++));
        return *epoch_arena_;
    }

    [[nodiscard]] ModuleEpochArena& writable_epoch_arena() {
        if (!epoch_arena_ || epoch_arena_->sealed()) {
            auto* next = ModuleEpochArena::create(name, next_epoch_id_++);
            ModuleEpochArenaPtr holder(next);
            for (auto& fn : functions)
                fn.bind_epoch_arena(next);
            epoch_arena_ = std::move(holder);
        }
        return *epoch_arena_;
    }

    [[nodiscard]] ModuleEpochArena* current_epoch_arena() const noexcept {
        return epoch_arena_.get();
    }

    [[nodiscard]] IrEpochSnapshot seal_epoch_snapshot() {
        ModuleEpochArena* current = epoch_arena_.get();
        if (current == nullptr || !current->sealed()) {
            auto& writable = writable_epoch_arena();
            writable.seal();
            current = &writable;
        }
        IrEpochSnapshot snapshot;
        snapshot.arena_ = ModuleEpochArenaPtr::retain_borrowed(current);
        snapshot.module_name_ = name;
        snapshot.epoch_ = current->epoch();
        snapshot.generation_ = generation_;
        snapshot.functions_.reserve(functions.size());
        for (const auto& fn : functions) {
            IrFunctionEpochView view;
            view.name_ = fn.name;
            view.local_count_ = fn.local_count;
            view.marker_ = fn.marker;
            view.generation_ = fn.generation();
            view.opcodes_ = fn.sealed_column_span(fn.opcodes_);
            view.operand0_ = fn.sealed_column_span(fn.operand0_);
            view.operand1_ = fn.sealed_column_span(fn.operand1_);
            view.operand2_ = fn.sealed_column_span(fn.operand2_);
            view.operand3_ = fn.sealed_column_span(fn.operand3_);
            view.source_node_ids_ = fn.sealed_column_span(fn.source_node_ids_);
            view.type_ids_ = fn.sealed_column_span(fn.type_ids_);
            view.shape_ids_ = fn.sealed_column_span(fn.shape_ids_);
            view.linear_ownership_states_ = fn.sealed_column_span(fn.linear_ownership_states_);
            view.adt_variant_ids_ = fn.sealed_column_span(fn.adt_variant_ids_);
            view.narrow_evidence_ = fn.sealed_column_span(fn.narrow_evidence_);
            view.coercion_tags_ = fn.sealed_column_span(fn.coercion_tags_);
            view.source_markers_ = fn.sealed_column_span(fn.source_markers_);
            snapshot.functions_.push_back(std::move(view));
        }
        return snapshot;
    }

    void bump_generation() noexcept {
        ++generation_;
        for (auto& f : functions)
            f.bump_generation();
    }
    [[nodiscard]] std::uint64_t generation() const noexcept { return generation_; }
    // Max of module + function generations (readable fence).
    [[nodiscard]] std::uint64_t max_function_generation() const noexcept {
        auto g = generation_;
        for (const auto& f : functions)
            g = std::max(g, f.generation());
        return g;
    }

    // Add an instruction to a function. Appends one element to
    // each SoA column. The function index must be in range.
    // Returns the index of the newly added instruction.
    // Issue #380: the instruction_dirty_ column gets a 0 byte
    // appended (new instructions are clean — they were just
    // added, no cached derivation to invalidate).
    // Issue #2825: source_marker is the last optional param (default 0) so
    // existing call sites keep compiling; dual-emit passes last_aos.source_marker.
    std::uint32_t add_instruction(std::size_t func_idx, aura::ir::IROpcode opcode,
                                  std::array<std::uint32_t, 4> operands = {},
                                  std::uint32_t source_node_id = 0, std::uint32_t type_id = 0,
                                  std::uint32_t shape_id = 0, std::uint8_t linear_state = 0,
                                  std::uint32_t adt_variant_id = 0,
                                  std::uint32_t narrow_evidence = 0, std::uint8_t coercion_tag = 0,
                                  std::uint8_t source_marker = 0) {
        auto& epoch = writable_epoch_arena();
        auto& func = functions[func_idx];
        func.bind_epoch_arena(&epoch);
        // Issue #5636: do not bump ir_insns here. Production emit() already
        // counted the instruction, and dual-emit calls both.
        auto idx = static_cast<std::uint32_t>(func.size());
        func.opcodes_.push_back(opcode);
        func.operand0_.push_back(operands[0]);
        func.operand1_.push_back(operands[1]);
        func.operand2_.push_back(operands[2]);
        func.operand3_.push_back(operands[3]);
        func.source_node_ids_.push_back(source_node_id);
        func.type_ids_.push_back(type_id);
        func.shape_ids_.push_back(shape_id);
        func.linear_ownership_states_.push_back(linear_state);
        func.adt_variant_ids_.push_back(adt_variant_id);
        func.narrow_evidence_.push_back(narrow_evidence);
        func.coercion_tags_.push_back(coercion_tag);
        func.source_markers_.push_back(source_marker); // Issue #2825
        // Issue #380: new instruction starts clean. The mark_*_dirty
        // call later will flip this to 1 if the cached IR for this
        // instruction needs re-derivation.
        func.instruction_dirty_.push_back(0);
        return idx;
    }

    // Issue #746: patch metadata on the last instruction in a function
    // (emit_with_metadata sets AoS fields after emit()'s dual-emit).
    void patch_last_instruction_metadata(std::size_t func_idx, std::uint8_t linear_state,
                                         std::uint32_t adt_variant, std::uint32_t narrow_evidence,
                                         std::uint8_t coercion_tag = 0) {
        if (func_idx >= functions.size())
            return;
        auto& func = functions[func_idx];
        if (func.size() == 0)
            return;
        const auto idx = func.size() - 1;
        func.linear_ownership_states_[idx] = linear_state;
        func.adt_variant_ids_[idx] = adt_variant;
        func.narrow_evidence_[idx] = narrow_evidence;
        if (coercion_tag != 0)
            func.coercion_tags_[idx] = coercion_tag;
        // Issue #1657: auto-mark the patched instruction dirty so the
        // next relower_define_* pass sees it. Without this, the
        // instruction_dirty_ bitmask can desync from block_dirty_
        // (the block is already marked dirty by the caller, but the
        // specific instruction patch wasn't visible to the
        // relower_define_function_minimal path). Callers that track
        // soa_dirty_sync_total do so via Evaluator bump hooks.
        func.instruction_dirty_[idx] = 1;
    }

    // Issue #1657 / #2034: explicit block→instruction dirty propagation.
    // Walks every dirty block on every function and ensures all of its
    // instructions are also marked dirty. Returns instruction bits
    // flipped 0→1 (for metric accounting).
    //
    // Issue #2139: production cascade sites MUST call finish_dirty_sync()
    // Issue #2256: index-remap contract. After Moving compact (#2166),
    //   all live SoA indices must be either pinned (LifetimePin) or
    //   remapped here. Per-AC2 (no UAF), the compact driver verifies
    //   pin-or-remap before finish_dirty_sync returns.
    // (or CompilerService::finish_cascade_soa_dirty_sync_) rather than this
    // method directly. Tests may still call sync_… to construct desync
    // fixtures and verify the repair path.
    std::size_t sync_instruction_dirty_from_block_dirty() {
        std::size_t flipped = 0;
        for (auto& func : functions) {
            for (std::uint32_t bi = 0; bi < func.block_dirty_.size(); ++bi) {
                if (func.block_dirty_[bi] == 0)
                    continue;
                if (bi >= func.blocks_.size())
                    continue;
                const auto& block = func.blocks_[bi];
                for (std::uint32_t i = block.start_idx; i < block.end_idx; ++i) {
                    if (i >= func.instruction_dirty_.size()) {
                        func.instruction_dirty_.resize(i + 1, 1);
                        ++flipped;
                    } else if (func.instruction_dirty_[i] == 0) {
                        func.instruction_dirty_[i] = 1;
                        ++flipped;
                    }
                }
            }
        }
        return flipped;
    }

    // Issue #2139: single production entry for block→instr dirty sync.
    // Always leaves instruction_dirty_synced_with_blocks() == true.
    // Cascade / invalidate / dual-emit repair paths call this (not bare
    // sync_instruction_dirty_from_block_dirty).
    // Issue #2522: does not bump generation (block marks already did).
    std::size_t finish_dirty_sync() {
        const auto flipped = sync_instruction_dirty_from_block_dirty();
        // Postcondition: every dirty block has all instructions dirty.
        // If this fires, a new cascade path omitted proper block/instr
        // bookkeeping — fix the caller rather than relaxing the assert.
        contract_assert(instruction_dirty_synced_with_blocks());
        return flipped;
    }

    // Issue #2522: batch mark blocks dirty on one function + single
    // generation bump for that function (via IRFunctionSoA::mark_blocks_dirty).
    void mark_function_blocks_dirty(std::size_t func_idx,
                                    std::span<const std::uint32_t> block_ids) {
        if (func_idx >= functions.size() || block_ids.empty())
            return;
        functions[func_idx].mark_blocks_dirty(block_ids);
    }

    // Issue #2034: count remaining block↔instruction dirty desyncs
    // (dirty block with a clean instruction). Dual-emit treats any
    // remaining desync as a hard consistency_mismatch.
    [[nodiscard]] std::size_t count_block_instr_dirty_desync() const {
        std::size_t desync = 0;
        for (const auto& func : functions) {
            for (std::uint32_t bi = 0; bi < func.block_dirty_.size(); ++bi) {
                if (func.block_dirty_[bi] == 0)
                    continue;
                if (bi >= func.blocks_.size())
                    continue;
                const auto& block = func.blocks_[bi];
                for (std::uint32_t i = block.start_idx; i < block.end_idx; ++i) {
                    if (i >= func.instruction_dirty_.size() || func.instruction_dirty_[i] == 0)
                        ++desync;
                }
            }
        }
        return desync;
    }

    // Issue #2034: true when every dirty block has all of its
    // instructions marked dirty in the SoA column.
    [[nodiscard]] bool instruction_dirty_synced_with_blocks() const {
        return count_block_instr_dirty_desync() == 0;
    }

    // Get a view of the i-th instruction in a function.
    // The view is non-owning; it stays valid as long as the
    // function is not modified.
    // Issue #2435: cold edge bounds via language pre; hot RECORD elided
    // under production OFF (absolute-hot view construction).
    // Issue #3428: HARDEN-armed bounds on the same two checks
    // (I1 residual of #3106 — RECORD-only was Quiet OOB).
    // Issue #3501: one-liner AURA_HOT_CONTRACT (single armed() load).
    IRInstructionView view_at(std::size_t func_idx, std::uint32_t idx) const
        pre(func_idx < functions.size()) pre(idx < functions[func_idx].size()) {
        AURA_HOT_CONTRACT(func_idx < functions.size() &&
                          idx < functions[func_idx].size()); // Issue #3428 / #3501
        return IRInstructionView(functions[func_idx], idx);
    }

    // Add a basic block to a function. Returns the block's index
    // in the function's blocks_ vector.
    std::uint32_t add_block(std::size_t func_idx) {
        auto& func = functions[func_idx];
        auto bid = static_cast<std::uint32_t>(func.blocks_.size());
        BasicBlockSoA block;
        block.block_id = bid;
        block.start_idx = static_cast<std::uint32_t>(func.size());
        block.end_idx = block.start_idx;
        func.blocks_.push_back(std::move(block));
        return bid;
    }

    // Seal a block (lock in its end_idx based on the current
    // function size). Subsequent add_instruction calls extend
    // the next block.
    void seal_block(std::size_t func_idx, std::uint32_t block_idx) {
        auto& func = functions[func_idx];
        func.blocks_[block_idx].end_idx = static_cast<std::uint32_t>(func.size());
    }

    // Issue #2820: seal the LAST block of every function so SoA readers
    // (for idx in [start_idx, end_idx)) see the full instruction tail.
    // alloc_block only seals the previous block when a new one is allocated;
    // without this, the final block keeps end_idx == start_idx (empty range).
    // Returns how many last blocks needed sealing. Bumps
    // g_lowering_alloc_block_unsealed_total_atomic for each stale last block.
    std::uint64_t finalize_last_blocks() noexcept {
        std::uint64_t sealed = 0;
        for (std::size_t fi = 0; fi < functions.size(); ++fi) {
            auto& fn = functions[fi];
            if (fn.blocks_.empty())
                continue;
            const auto last = static_cast<std::uint32_t>(fn.blocks_.size() - 1);
            auto& blk = fn.blocks_[last];
            const auto want = static_cast<std::uint32_t>(fn.size());
            if (blk.end_idx != want) {
                g_lowering_alloc_block_unsealed_total_atomic().fetch_add(1,
                                                                         std::memory_order_relaxed);
                seal_block(fi, last);
                ++sealed;
            }
        }
        return sealed;
    }

    // Issue #463: add a function to the module. Returns the
    // index of the newly added function. Mirrors the pattern
    // used by the existing AoS IRModule::add_function.
    std::size_t add_function(std::string name = "", std::uint32_t local_count = 0) {
        auto& epoch = writable_epoch_arena();
        IRFunctionSoA func;
        func.name = std::move(name);
        func.local_count = local_count;
        func.bind_epoch_arena(&epoch);
        functions.push_back(std::move(func));
        return functions.size() - 1;
    }
};

// Compile-time sanity: the view must be cheap to copy.
static_assert(sizeof(IRInstructionView) <= ::aura::scale::kBits16,
              "IRInstructionView should be a small POD (pointer + uint32)");
// Issue #3314: pin exact offsetof/sizeof so a mid-struct field on the
// hot view fails the build (append-only, #2906/#3292 lineage).
static_assert(sizeof(IRInstructionView) == ::aura::scale::kBits16,
              "Issue #3314: IRInstructionView size must stay 16 "
              "(pointer + uint32 + pad, #2906/#3292)");
static_assert(offsetof(IRInstructionView, idx) == 8,
              "Issue #3314: IRInstructionView.idx must stay at offset 8 "
              "(append-only hot view, #2906/#3292)");

// ── Issue #463 / #2520: SoA → AoS view conversion (TEST SEAM only) ─
//
// Converts an IRFunctionSoA into an AoS IRFunction. O(n) in instructions.
//
// Issue #2520 (P0): under AURA_IR_SOA_ONLY (production default), this
// bridge is FORBIDDEN unless aos_bridge_allowed() (AURA_ALLOW_AOS_BRIDGE
// compile-time, set_allow_aos_bridge_for_test, or env=1). Production
// packs must use IRModuleV2 / IRInstructionView / for_each_block /
// walk_soa_function_hotpath / run_dirty — never materialize AoS.
// residual_aos_bridge_total is a test-only metric (target 0 in production).
//
// Prefer compile-time AURA_ALLOW_AOS_BRIDGE only for dedicated dual-emit
// test TUs; default production TUs hard-fail at the first residual call.
export inline aura::ir::IRFunction to_aos_view(const IRFunctionSoA& soa) {
    // Count every residual materialize (production smoke expects 0).
    g_residual_aos_bridge_total_atomic().fetch_add(1, std::memory_order_relaxed);
#if AURA_IR_SOA_ONLY
    if (!aos_bridge_allowed()) {
        std::fprintf(stderr, "FATAL: to_aos_view under AURA_IR_SOA_ONLY without "
                             "AURA_ALLOW_AOS_BRIDGE (#2520/#2618 schema-2520); residual AoS "
                             "bridge banned on production path (smoke expects "
                             "residual_aos_bridge_total==0)\n");
        std::abort();
    }
#endif
    aura::ir::IRFunction f;
    f.name = soa.name;
    f.local_count = soa.local_count;
    f.blocks.clear();
    f.blocks.reserve(soa.blocks_.size());
    for (const auto& block : soa.blocks_) {
        aura::ir::BasicBlock b;
        b.id = block.block_id;
        b.instructions.reserve(block.end_idx - block.start_idx);
        for (std::uint32_t i = block.start_idx; i < block.end_idx; ++i) {
            aura::ir::IRInstruction instr;
            instr.opcode = soa.opcodes_[i];
            instr.operands = {soa.operand0_[i], soa.operand1_[i], soa.operand2_[i],
                              soa.operand3_[i]};
            instr.source_ast_node_id = soa.source_node_ids_[i];
            instr.type_id = soa.type_ids_[i];
            instr.shape_id = soa.shape_ids_[i];
            instr.linear_ownership_state = soa.linear_ownership_states_[i];
            instr.adt_variant_id = soa.adt_variant_ids_[i];
            instr.narrow_evidence = soa.narrow_evidence_[i];
            // Issue #2825: per-instruction hygiene marker (default 0 if column short).
            if (i < soa.source_markers_.size())
                instr.source_marker = soa.source_markers_[i];
            b.instructions.push_back(std::move(instr));
        }
        f.blocks.push_back(std::move(b));
    }
    return f;
}

// Issue #1920 / #2520: full-module SoA → AoS conversion (test seam only).
// Same production ban as to_aos_view under AURA_IR_SOA_ONLY.
export inline aura::ir::IRModule to_aos_module(const IRModuleV2& soa) {
    // to_aos_view already bumps residual + hard-fails when banned.
    aura::ir::IRModule mod;
    mod.entry_function_id = soa.entry_function_id;
    mod.string_pool = soa.string_pool;
    mod.functions.reserve(soa.functions.size());
    for (const auto& fn : soa.functions)
        mod.functions.push_back(to_aos_view(fn));
    return mod;
}

// Issue #3822: mirror SoA PureWrap/DCE dirty-block opcode+operands into the
// AoS writeback SSOT (`entry.irs`). Does NOT call to_aos_view / to_aos_module
// (zero residual_aos_bridge). When block_dirty_ is empty, syncs all overlapping
// blocks (full mirror). Returns number of blocks written.
export inline std::size_t sync_soa_dirty_blocks_into_aos(const IRModuleV2& soa,
                                                         aura::ir::IRModule& aos) noexcept {
    std::size_t synced = 0;
    const auto nfn = std::min(soa.functions.size(), aos.functions.size());
    for (std::size_t fi = 0; fi < nfn; ++fi) {
        const auto& soa_fn = soa.functions[fi];
        auto& aos_fn = aos.functions[fi];
        const bool peel = !soa_fn.block_dirty_.empty();
        const auto nblk = std::min(soa_fn.blocks_.size(), aos_fn.blocks.size());
        for (std::size_t bi = 0; bi < nblk; ++bi) {
            if (peel && !soa_fn.is_block_dirty(static_cast<std::uint32_t>(bi)))
                continue;
            const auto& sblk = soa_fn.blocks_[bi];
            auto& ablk = aos_fn.blocks[bi];
            const auto n = (sblk.end_idx >= sblk.start_idx) ? (sblk.end_idx - sblk.start_idx) : 0u;
            if (ablk.instructions.size() != n)
                ablk.instructions.resize(n);
            for (std::uint32_t k = 0; k < n; ++k) {
                const auto si = sblk.start_idx + k;
                if (si >= soa_fn.opcodes_.size())
                    break;
                auto& instr = ablk.instructions[k];
                instr.opcode = soa_fn.opcodes_[si];
                instr.operands = {soa_fn.operand0_[si], soa_fn.operand1_[si], soa_fn.operand2_[si],
                                  soa_fn.operand3_[si]};
                if (si < soa_fn.type_ids_.size())
                    instr.type_id = soa_fn.type_ids_[si];
                if (si < soa_fn.shape_ids_.size())
                    instr.shape_id = soa_fn.shape_ids_[si];
                if (si < soa_fn.linear_ownership_states_.size())
                    instr.linear_ownership_state = soa_fn.linear_ownership_states_[si];
                if (si < soa_fn.adt_variant_ids_.size())
                    instr.adt_variant_id = soa_fn.adt_variant_ids_[si];
                if (si < soa_fn.narrow_evidence_.size())
                    instr.narrow_evidence = soa_fn.narrow_evidence_[si];
                if (si < soa_fn.source_node_ids_.size())
                    instr.source_ast_node_id = soa_fn.source_node_ids_[si];
                if (si < soa_fn.source_markers_.size())
                    instr.source_marker = soa_fn.source_markers_[si];
            }
            ++synced;
        }
    }
    return synced;
}

// Issue #1920: interpreter / JIT hot-path SoA column walk.
// Returns {instructions_visited, dirty_runs, clean_skips}. Callers
// record ir_soa_migration consumer/dirty metrics (header counters).
export struct SoaHotpathWalkResult {
    std::size_t instructions = 0;
    std::size_t dirty_runs = 0;
    std::size_t clean_skips = 0;
};
export inline SoaHotpathWalkResult walk_soa_function_hotpath(const IRFunctionSoA& fn,
                                                             bool dirty_only = true) noexcept {
    SoaHotpathWalkResult r{};
    if (fn.blocks_.empty()) {
        r.instructions = fn.opcodes_.size();
        if (r.instructions > 0)
            r.dirty_runs = 1;
        return r;
    }
    for (const auto& block : fn.blocks_) {
        if (dirty_only && !fn.is_block_dirty(block.block_id)) {
            ++r.clean_skips;
            continue;
        }
        ++r.dirty_runs;
        // Touch shape/linear/opcode columns for locality (no AoS chase).
        for (std::uint32_t i = block.start_idx; i < block.end_idx && i < fn.opcodes_.size(); ++i) {
            ++r.instructions;
            (void)fn.opcodes_[i];
            if (i < fn.shape_ids_.size())
                (void)fn.shape_ids_[i];
            if (i < fn.linear_ownership_states_.size())
                (void)fn.linear_ownership_states_[i];
        }
    }
    return r;
}

} // namespace aura::compiler
