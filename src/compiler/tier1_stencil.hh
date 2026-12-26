// tier1_stencil.hh — Issue #6169: Copy-and-Patch Tier-1 baseline JIT.
//
// Compiles the pure scalar/control-flow subset of Aura FlatFunction into a
// concatenated sequence of LLVM-generated machine-code stencils (aarch64 or
// x86_64), patching slot offsets, immediates, helper addresses and relative
// branches.  Tier-1 carries a frame-local backedge counter + periodic tier
// state / safepoint check and falls back to the interpreter for anything out
// of the scalar subset or on fixnum overflow.
#ifndef AURA_COMPILER_TIER1_STENCIL_HH
#define AURA_COMPILER_TIER1_STENCIL_HH

#include "aura_jit.h"

#include <array>
#include <atomic>
#include <cstdint>

namespace aura::jit::tier1 {

struct CompileResult {
    ScalarFn fn = nullptr;
    std::uint32_t code_bytes = 0;
    std::uint32_t instruction_count = 0;
};

struct Stats {
    std::uint64_t compiled = 0;
    std::uint64_t compile_ns_total = 0;
    std::uint64_t compile_ns_max = 0;
    std::uint64_t calls = 0;
    std::uint64_t code_bytes = 0;
    std::uint64_t live_mappings = 0;
    std::uint64_t retired_mappings = 0;
    std::uint64_t unmapped_mappings = 0;
};

[[nodiscard]] CompileResult compile(const FlatFunction& flat_fn);
// Issue #6233: release a Tier-1 executable mapping once superseded (Tier-2
// promotion, rebind, or slot teardown). Actual munmap waits until no Tier-1
// frame is active on any thread (zero-UAF W^X reclamation).
void release(ScalarFn entry) noexcept;

// Native call bridge for stencil-compiled slots: sets the current tier state
// pointer (checked by loop backedges) and clears/reads the fallback flag.
void begin_call(const std::atomic<int>* tier_state) noexcept;
[[nodiscard]] bool end_call() noexcept;
void clear_fallback() noexcept;
[[nodiscard]] bool take_fallback() noexcept;

// Issue #6266: Tier-1 prologue calls aura_tier1_note_call with no operands.
// Install the lifecycle/hotness unit key on the calling thread for the
// lifetime of a Tier-1 ScalarFn so note_call can update lifecycle:bindings
// (same as the LLVM Tier-2 / interpreter paths). Nested calls save/restore.
class LifecycleUnitScope {
public:
    LifecycleUnitScope(std::uint64_t source_id, const std::array<std::uint32_t, 3>& unit) noexcept;
    ~LifecycleUnitScope() noexcept;
    LifecycleUnitScope(const LifecycleUnitScope&) = delete;
    LifecycleUnitScope& operator=(const LifecycleUnitScope&) = delete;
    LifecycleUnitScope(LifecycleUnitScope&&) = delete;
    LifecycleUnitScope& operator=(LifecycleUnitScope&&) = delete;

private:
    std::uint64_t prev_source_id_ = 0;
    std::uint32_t prev_define_sym_ = 0xffffffffu;
    std::uint32_t prev_source_node_ = 0xffffffffu;
    std::uint32_t prev_body_id_ = 0xffffffffu;
    bool prev_valid_ = false;
};

[[nodiscard]] Stats stats() noexcept;
void reset_stats_for_test() noexcept;

} // namespace aura::jit::tier1

#endif // AURA_COMPILER_TIER1_STENCIL_HH
