#include "core/scale_constants.hh"
// aura_jit.h — LLVM ORC JIT backend for Aura IR
#ifndef AURA_JIT_H
#define AURA_JIT_H

#include <array>
#include <cstdint>
#include <cstddef>
#include <atomic>
#include <cstdio>
#include <memory>
#include <functional>
#include <string>
#include <vector>

extern "C" int aura_jit_runtime_reset_suppressed_this_thread(void) noexcept;
extern "C" void aura_jit_suppress_runtime_reset_this_thread(int enable) noexcept;

namespace aura::jit {

// Issue #6275: AuraJIT::init() resets the process runtime for a fresh
// session (string/float pools, hash tables, closure caches). A
// CompilerService compiling for a live Evaluator must not wipe the state
// that evaluator is using, so its lazy JIT init suppresses that reset.
struct RuntimeResetSuppressGuard {
    RuntimeResetSuppressGuard() noexcept
        : previous_(aura_jit_runtime_reset_suppressed_this_thread()) {
        aura_jit_suppress_runtime_reset_this_thread(1);
    }
    ~RuntimeResetSuppressGuard() noexcept {
        aura_jit_suppress_runtime_reset_this_thread(previous_);
    }
    RuntimeResetSuppressGuard(const RuntimeResetSuppressGuard&) = delete;
    RuntimeResetSuppressGuard& operator=(const RuntimeResetSuppressGuard&) = delete;
    RuntimeResetSuppressGuard(RuntimeResetSuppressGuard&&) = delete;
    RuntimeResetSuppressGuard& operator=(RuntimeResetSuppressGuard&&) = delete;

private:
    int previous_;
};

// Flat instruction format for JIT compilation (C-compatible)
struct FlatInstruction {
    uint32_t opcode;
    uint32_t ops[4];
    // Issue #60 Iter 2: shape_id from the per-function shape_map.
    // 0 = unknown / Dynamic. The JIT uses this for L1 fast paths
    // (OpAdd etc.) and for L2 layout specialization.
    uint32_t shape_id;
    // Issue #538: occurrence-narrowing evidence from IR metadata.
    // Non-zero enables GuardShape / CastOp zero-overhead fast paths.
    uint32_t narrow_evidence = 0;
    // Issue #538: static TypeId for JIT specialization when set.
    uint32_t type_id = 0;
    // Issue #684: linear ownership from IRFunctionSoA metadata column.
    uint8_t linear_ownership_state = 0;
    // Issue #684: instruction_dirty_ bit from SoA — non-zero triggers deopt.
    uint8_t dirty = 0;
    // Issue #1610 / #1616: SyntaxMarker from IRInstruction::source_marker
    // (0=User, 1=MacroIntroduced, 2=BoolLiteral). JIT lower() applies
    // conservative hygiene policy (no L2 shape specialization; deopt
    // when combined with dirty).
    uint8_t source_marker = 0;
    // Issue #1616: AST provenance id mirrored from IRInstruction.
    uint32_t provenance = 0;
};

// Issue #60 Iter 3: shape encoding constants for the shape_map byte.
// These are JIT wire values (0=Dynamic), NOT compiler::shape::ShapeID
// (which is 0=Unknown, 1=Any, 2=Int...). Keep the kJit prefix so the two
// encodings cannot be confused at a call site.
constexpr uint32_t kJitShapeInt = 1;
constexpr uint32_t kJitShapeFloat = 2;
constexpr uint32_t kJitShapeBool = 3;
constexpr uint32_t kJitShapeString = 4;
constexpr uint32_t kJitShapeVoid = 5;
constexpr uint32_t kJitShapePair = 10;
constexpr uint32_t kJitShapeVector = 11;
constexpr uint32_t kJitShapeHash = 12;
constexpr uint32_t kJitShapeClosure = 13;
constexpr uint32_t kJitShapeRef = 14;

struct FlatBlock {
    uint32_t id;
    const FlatInstruction* instructions;
    uint32_t num_instructions;
};

// Issue #6170: profile-guided guarded devirtualization/inlining hint.
// When the caller block/instr matches, the JIT guards the callee word against
// expected_callee_word and branches to the inlined entry block on a hit,
// otherwise it falls through to the unchanged generic call path.
struct FlatDevirtSpec {
    std::uint32_t block_id = 0;
    std::uint32_t instr_index = 0;
    std::uint32_t entry_block = 0;
    std::uint32_t reserved = 0;
    std::uint64_t expected_callee_word = 0;
};

// Issue #6170: feedback branch direction counts injected as LLVM branch-weight
// metadata and llvm.expect on the conditional branch.
struct FlatBranchWeight {
    std::uint32_t block_id = 0;
    std::uint32_t instr_index = 0;
    std::uint32_t taken = 0;
    std::uint32_t not_taken = 0;
};

struct FlatFunction {
    const char* name;
    uint32_t entry_block;
    uint32_t local_count;
    uint32_t arg_count;
    const FlatBlock* blocks;
    uint32_t num_blocks;
    // Closure support: func_id mapping
    const uint32_t* func_id_map; // [arg_count] maps local slots to IR func IDs
    uint32_t num_callees;        // number of entries in func_id_map
    // Type tags for const values: [local_count], 0=Int, 1=Bool, 5=Void, 255=Dynamic
    const uint8_t* const_tags;
    // Shape map for speculative JIT: [local_count], 0=Dynamic, 1=Int, 2=Float,
    // 3=Bool, 4=String, 5=Void, 10=Pair, 11=Vector, 12=Hash.
    // When non-null, the JIT will skip tag checks for known shapes.
    // A shape guard is generated at function entry to verify runtime shapes match.
    const uint8_t* shape_map;
    // Escape analysis map: [local_count], 0=NON_ESCAPING, 1=ESCAPED.
    // When non-null, MakePair ops with ESCAPED result slots use heap allocation;
    // NON_ESCAPING result slots use arena (bump) allocation.
    const uint8_t* escape_map;
    uint8_t region; // 0=Default, 1=Performance, 2=Evolution
    // Issue #1640: function-level linear ownership stamp for AOT mangle
    // (0 = Untracked / no linear captures). Paired with env_frame_version
    // in mangle_aot_name for captured-env drift detection.
    uint8_t linear_ownership_state = 0;
    // Issue #2022: function-level SyntaxMarker (0=User, 1=MacroIntroduced).
    // Set from IRFunction::marker / OR of instruction source_marker during
    // FlatFunction build so native metadata retains MacroIntroduced after JIT.
    // Non-macro path leaves 0 — no extra work in lower().
    uint8_t source_marker = 0;
    // Issue #2022: representative provenance id for macro-origin functions
    // (first non-zero instruction provenance when source_marker==1).
    uint32_t provenance = 0;
    // Issue #4601: number of captured environment cells. The runtime
    // copies the closure's env values into locals[0..env_count-1] and the
    // call arguments after them, so a direct self-call can rebuild the
    // callee frame from this function's own env prefix. Trailing field so
    // positional FlatFunction initializers stay source-compatible.
    uint32_t env_count = 0;
    // Issue #5222: dotted rest parameter. The emitter binds the last
    // parameter to a list of the trailing actual arguments instead of
    // the single argument at that buffer index (AOT produced #f for
    // (sorted? (list 1 2 3)) once std/sort's sorted? became variadic).
    bool variadic = false;
    // Issue #6025: hotness unit key provenance from IRFunction. A zero
    // source_id means synthetic / per-binding tier code: its call was
    // already counted at the interpreter entry, so the native prologue
    // must not add a second count.
    uint64_t hotness_source_id = 0;
    uint32_t hotness_define_sym = 0xffffffffu;
    uint32_t hotness_source_node = 0xffffffffu;
    uint32_t hotness_body_id = 0xffffffffu;
    // Issue #6031: tier state word (2 = Live). Loop backedges check it and
    // exit through the shared deopt sentinel when invalidated.
    const std::atomic<int>* adaptive_state = nullptr;
    // Issue #6037: persistent object cache requires relocatable code: no
    // process-local absolute pointers may be baked into the module.
    bool relocatable_code = false;
    // Human-readable name for the perf map when name is a deterministic
    // persistent-cache symbol (__tieraot_<key>).
    const char* perf_name = nullptr;
    // Issue #6170: monomorphic/bimorphic guarded devirtualization specs and
    // feedback branch weights. Fixed inline arrays keep the function record
    // pointer-stable across tier jobs and AOT snapshots.
    static constexpr std::uint32_t kMaxDevirtSpecs = 8;
    static constexpr std::uint32_t kMaxBranchWeights = 8;
    std::array<FlatDevirtSpec, kMaxDevirtSpecs> devirt_specs{};
    std::uint32_t num_devirt_specs = 0;
    std::array<FlatBranchWeight, kMaxBranchWeights> branch_weights{};
    std::uint32_t num_branch_weights = 0;
};

using ScalarFn = int64_t (*)(int64_t*, uint32_t);
// Alias for runtime registration with same signature
using ScalarFn32 = int64_t (*)(int64_t*, uint32_t);

// Runtime function pointer types for JIT symbol registration
using JitAllocClosureFn = int64_t (*)(int64_t func_id);
using JitClosureCaptureFn = void (*)(int64_t closure_id, int64_t idx, int64_t val);
using JitClosureCallFn = int64_t (*)(int64_t closure_id, int64_t* args, int64_t argc);
using JitNewCellFn = int64_t (*)();
using JitCellGetFn = int64_t (*)(int64_t cell_id);
using JitCellSetFn = void (*)(int64_t cell_id, int64_t val);

// Function metadata for registering compiled functions with runtime
// Issue #6171: read-only precise deoptimization metadata. Each guard exit maps
// the spilled Aura frame slots (spill_buf[i] == logical local slot i, 8 bytes
// each) back to the logical block/instruction resume coordinate.
struct DeoptPoint {
    std::string function_name;
    std::uint32_t block_id = 0;
    std::uint32_t instruction_index = 0;
    std::uint32_t local_count = 0;
    std::uint32_t deopt_id = 0;
    std::uint32_t spill_slot_bytes = 8;
};

std::uint64_t deopt_metadata_count() noexcept;
std::vector<DeoptPoint> deopt_metadata_snapshot();
void deopt_metadata_clear_for_test() noexcept;

struct FunctionMeta {
    std::string name;
    ScalarFn fn_ptr;
    uint32_t local_count;
    uint32_t arg_count;
    uint32_t env_count;
    // Issue #2022: native-side MacroIntroduced tag surviving JIT/AOT.
    // Queried after native code is live (deopt / provenance / self-evo).
    uint8_t source_marker = 0;
    uint32_t provenance = 0;
};

class AuraJIT {
public:
    AuraJIT();
    AuraJIT(const AuraJIT&) = delete;
    AuraJIT& operator=(const AuraJIT&) = delete;
    AuraJIT(AuraJIT&&) = delete;
    AuraJIT& operator=(AuraJIT&&) = delete;
    ~AuraJIT();

    bool available() const;
    ScalarFn compile(const FlatFunction& fn);
    void* get_function_ptr(const char* name);
    // Issue #6167: parallel ORC compile observability and test hooks.
    [[nodiscard]] std::uint64_t peak_concurrent_compiles() const noexcept;
    [[nodiscard]] std::uint64_t stale_compile_drops() const noexcept;
    // Issue #6168: function-level two-level hash cache observability.
    [[nodiscard]] std::uint64_t body_only_recompiles() const noexcept;
    [[nodiscard]] std::uint64_t interface_changed_recompiles() const noexcept;
    void set_compile_begin_hook_for_test(std::function<void()> hook);
    void set_before_publish_hook_for_test(std::function<void()> hook);
    // Issue #5643: per-function byte mask of integer promoted cells (1 =
    // pcell). The frame-deopt host materializes a real interpreter cell for
    // each marked spill slot. Empty when the function has none.
    std::vector<std::uint8_t> deopt_pcell_mask(const char* name);

    // Issue #170 Phase 1: AOT (ahead-of-time) compilation
    // entry points. These let external tools (benchmark
    // harnesses, AOT experiments, static analysis passes)
    // reuse the same LLVM pipeline that the JIT uses, but
    // emit a standalone artifact instead of in-memory code.
    //
    // compile_to_llvm_ir: returns the textual LLVM IR
    //   (for the most recently compiled module) as a
    //   std::string. Useful for static analysis (e.g.,
    //   `lli`, `opt -O2` on the IR to get a sense of
    //   achievable perf without going through the full
    //   LLVM codegen).
    //
    // compile_to_object_file: writes the most recently
    //   compiled module to disk as a native .o file. The
    //   file can be linked with any C linker to produce a
    //   standalone executable. Useful for AOT experiments
    //   (compile once, run many times).
    //
    // Both return false / empty on failure (no module
    // compiled yet, or the LLVM pipeline failed). On success,
    // the module is still resident in the JIT (no side
    // effect on subsequent compile() calls).
    std::string compile_to_llvm_ir();
    bool compile_to_object_file(const std::string& path);

    // Issue #1516: per-function AOT — emit IR / native object for a
    // previously compiled function (keyed by IR func_id registered
    // via register_function, or by function name). Unlike
    // compile_to_* which only sees the most recent module, these
    // retain one module snapshot per function so multi-function
    // EDA/hardware static-link builds can AOT selectively.
    // Returns empty / false when the function was never compiled
    // or the AOT snapshot was invalidated.
    std::string compile_function_to_llvm_ir(std::uint32_t func_id);
    bool compile_function_to_object(std::uint32_t func_id, const std::string& path);
    std::string compile_function_to_llvm_ir_by_name(const char* name);
    bool compile_function_to_object_by_name(const char* name, const std::string& path);
    // Issue #6037: emit the per-function relocatable object into memory and
    // load a previously emitted object through LLJIT (persistent code cache).
    bool compile_function_to_object_buffer(const char* name, std::string& out_object);
    ScalarFn load_object_buffer(const char* name, std::string_view object_bytes,
                                std::uint8_t source_marker = 0, std::uint32_t provenance = 0,
                                const char* perf_name = nullptr);

    // Issue #6314: bounded AOT snapshot cache and explicit release so
    // short-lived / tier-worker compiles (e.g. __tieraot_<key>) do not retain
    // LLVMContext instances in heap indefinitely.
    static constexpr std::size_t kDefaultMaxAotSnapshots = 256;
    bool release_aot_snapshot(const char* name);
    void release_last_module_snapshot();
    void set_max_aot_snapshots(std::size_t max_entries);
    std::size_t max_aot_snapshots() const noexcept;
    std::size_t aot_snapshot_count() const noexcept;

    // Issue #6338 / #6330: deferred quiescent reclamation of retired JIT
    // ResourceTrackers so in-flight native frames never hit executable-page UAF.
    std::size_t retired_tracker_count() const noexcept;
    std::uint64_t reclaimed_tracker_count() const noexcept;
    std::size_t drain_retired_if_quiescent() noexcept;

    // Register a compiled function with the runtime for closure calls
    void register_function(int64_t func_id, ScalarFn fn_ptr, uint32_t local_count,
                           uint32_t arg_count, uint32_t env_count, const char* name = nullptr);

    // Issue #2022: register with optional MacroIntroduced marker + provenance
    // so the native side-table / FunctionMeta retain hygiene after JIT/AOT.
    void register_function(int64_t func_id, ScalarFn fn_ptr, uint32_t local_count,
                           uint32_t arg_count, uint32_t env_count, const char* name,
                           uint8_t source_marker, uint32_t provenance);

    // Get all compiled functions metadata
    const std::vector<FunctionMeta>& compiled_functions() const;

    // Issue #2022: query MacroIntroduced identity for a live native function
    // (by name). Returns 0 when unknown / User; 1 when MacroIntroduced was
    // preserved at compile/register. Provenance is 0 when unavailable.
    uint8_t fn_source_marker(const char* name) const;
    uint32_t fn_provenance(const char* name) const;

    // Register an external C symbol with the JIT (e.g., from dlopen)
    void register_symbol(const char* name, void* ptr);

    // Issue #193: per-function unhandled-opcode count. Returns
    // the number of unhandled opcodes the JIT's lower() has
    // recorded for the most recent compile of `name`. Returns
    // 0 if the function was never compiled or has never hit
    // an unhandled opcode.
    std::uint64_t unhandled_opcode_count_for_function(const char* name) const;

    // Set string pool for OpConstString support. Must be called before compile().
    // The pool pointer must remain valid for the lifetime of all compilations.
    void set_string_pool(const std::vector<std::string>* pool);

    // ── JIT metrics (Issue #114) ────────────────
    // Counters exposed for observability. All atomic; safe to
    // read from any thread at any time. Cheap (relaxed load).
    struct Metrics {
        std::atomic<std::uint64_t> compile_count{0};
        std::atomic<std::uint64_t> compile_total_us{0};
        std::atomic<std::uint64_t> hot_swap_count{0};
        std::atomic<std::uint64_t> verify_fail_count{0};
        std::atomic<std::uint64_t> add_module_fail_count{0};
        std::atomic<std::uint64_t> inlined_prim_count{0}; // fast-path
        std::atomic<std::uint64_t> slow_prim_count{0};    // aura_prim_call path
        std::atomic<std::uint64_t> cached_function_count{0};
        // Issue #170 Phase 1 / item #1: counter for IROpcodes that
        // the JIT lowering doesn't have a case for. The default
        // branch in lower() increments this and writes a sentinel
        // (0) to the result slot — this is the "visible default"
        // that replaces the previously-silent write-0 behavior.
        // spec_jit_controller (Phase 2 / item #1) will consume this
        // to auto-deopt hot functions that hit unhandled opcodes.
        std::atomic<std::uint64_t> unhandled_opcode_count{0};
        // Issue #170 Phase 2 / item #3: counter for runtime helper
        // calls that the JIT inlined as intrinsics. Tracks the
        // payoff of the runtime→intrinsics migration. Starts at
        // 0; increments each time a lowering replaces a runtime
        // call with an inline sequence (LLVM IR or always_inline
        // function). Provides a single number for observability +
        // perf regression detection.
        std::atomic<std::uint64_t> intrinsic_count{0};
        // Issue #4570 (L1): compile-time counts of the L1 lowerings —
        // function-local cells scalar-replaced, add/sub/mul and compare
        // sites given the both-fixnum fast path, and compares fused with
        // their consuming branch (icmp + br, no #t/#f materialization).
        std::atomic<std::uint64_t> l1_cells_promoted_total{0};
        std::atomic<std::uint64_t> l1_fixnum_fast_total{0};
        std::atomic<std::uint64_t> l1_cmp_branch_fused_total{0};
        // Issue #4601: recursive self-call sites lowered to a direct call
        // of the function's own native body (closure-id + DefineVersion
        // guarded), skipping aura_closure_call and the argument cell read.
        std::atomic<std::uint64_t> l1_self_call_total{0};
        // Issue #4571 (L2): car/cdr sites lowered to the inline
        // segment-directory read (no call, no lock on the hit path).
        std::atomic<std::uint64_t> l2_pair_inline_total{0};
        // Issue #4573: MakePair slots scalar-replaced (fields in registers).
        std::atomic<std::uint64_t> l3_pairs_scalar_replaced_total{0};
        // Issue #4605 §1: scalar-replaced pair fields kept as a raw double
        // (a provably-float field of a pair that never leaves the
        // activation). The float box is sunk to the escape point.
        std::atomic<std::uint64_t> l3_pairs_float_fields_total{0};
        // Issue #461: explicit IRInterpreter fallback counter.
        // Bumped by the runtime stub `aura_jit_fallback_to_interpreter`
        // each time the JIT lower() default case routes through
        // it instead of writing a sentinel. The P0 ship doesn't
        // yet emit an LLVM call to the stub (that requires
        // module-level function declaration; out of scope). The
        // metric is observable now and ready to be wired into
        // the lower() default case in the follow-up.
        std::atomic<std::uint64_t> fallback_count{0};
        // Issue #461 / #1512: consistency violations — set by the
        // post-mutation consistency harness (JIT vs IRInterpreter
        // side-by-side compare) or by record_consistency_result().
        // Starts at 0; the harness bumps it when results differ.
        std::atomic<std::uint64_t> consistency_violations{0};
        // Issue #1512: side-by-side compare counters (match + total).
        std::atomic<std::uint64_t> consistency_compare_total{0};
        std::atomic<std::uint64_t> consistency_match_total{0};
        // Issue #1512: bitmasks for opcode coverage (kIROpcodeCount=55 ≤ 64).
        // Bit i set ⇔ opcode i successfully lowered in some compile.
        std::atomic<std::uint64_t> opcode_covered_mask{0};
        // Bit i set ⇔ opcode i hit the unhandled default branch.
        std::atomic<std::uint64_t> opcode_unhandled_mask{0};
        // Issue #1285: exception opcode coverage (TryBegin/End/Raise/IsError).
        // Bumped each time lower() handles those opcodes so Agents can
        // confirm JIT EH coverage vs unhandled_opcode_count.
        std::atomic<std::uint64_t> exception_opcode_lowered{0};
        // Issue #1516: bitset of EH opcodes successfully lowered
        // (bit0=IsError, bit1=TryBegin, bit2=TryEnd, bit3=Raise).
        // popcount → exception_opcode_coverage_count() (0..4).
        std::atomic<std::uint64_t> exception_opcode_mask{0};
        // Issue #1516: per-function AOT emit counters.
        std::atomic<std::uint64_t> aot_per_function_ir_total{0};
        std::atomic<std::uint64_t> aot_per_function_object_total{0};
        std::atomic<std::uint64_t> aot_per_function_miss_total{0};
        std::atomic<std::uint64_t> aot_last_module_object_total{0};
        // Issue #6314: live AOT context count + LRU eviction/release counters.
        std::atomic<std::uint64_t> aot_live_contexts{0};
        std::atomic<std::uint64_t> aot_snapshot_evictions_total{0};
        std::atomic<std::uint64_t> aot_snapshot_releases_total{0};
        // Issue #1289: fail-fast default branch (return false → compile nullptr).
        std::atomic<std::uint64_t> unhandled_fail_fast_total{0};
        // Issue #1288: GuardShape paths that also probe linear_ownership_state.
        std::atomic<std::uint64_t> guard_shape_linear_unified_checks{0};
        // Issue #1514: partial recompile requests + dirty blocks observed.
        std::atomic<std::uint64_t> partial_recompile_requests{0};
        std::atomic<std::uint64_t> partial_recompile_dirty_blocks_total{0};
        std::atomic<std::uint64_t> partial_recompile_cache_evictions{0};
        // Issue #1522: fn_trackers_ batch deopt (bridge epoch bump notify).
        std::atomic<std::uint64_t> batch_deopt_for_total{0};
        std::atomic<std::uint64_t> batch_deopt_entries_marked{0};
        std::atomic<std::uint64_t> deopt_pending_invoke_fallbacks{0};
        // Issue #1477: JIT-side dual-epoch fence counter.
        std::atomic<std::uint64_t> jit_epoch_stale_check_total{0};
        // Issue #1536: bulk walk_active_closures (invalidate-time batch).
        std::atomic<std::uint64_t> walk_active_closures_total{0};
        std::atomic<std::uint64_t> walk_active_closures_examined{0};
        std::atomic<std::uint64_t> walk_active_closures_stale_found{0};
        // Issue #1537: Apply-prologue dual-epoch check (per native call).
        std::atomic<std::uint64_t> prologue_epoch_check_total{0};
        std::atomic<std::uint64_t> prologue_epoch_stale_deopt_total{0};
        std::atomic<std::uint64_t> prologue_emit_total{0};
        // Issue #1917: critical opcode lower success / unhandled + PrimCall fast-path.
        std::atomic<std::uint64_t> critical_opcode_lowered_total{0};
        std::atomic<std::uint64_t> critical_opcode_unhandled_total{0};
        std::atomic<std::uint64_t> primcall_fastpath_hits{0};
        std::atomic<std::uint64_t> apply_site_epoch_probe_total{0};

        // Format as a single-line string for telemetry / log output.
        // Caller-provided buffer; returns the same pointer.
        char* format(char* buf, std::size_t buf_size) const noexcept;
    };
    const Metrics& metrics() const noexcept { return metrics_; }
    // Non-const accessor for tests + mutation. Production code
    // should prefer the const overload + the free-form update
    // methods (compile_count.fetch_add(1, ...), etc.).
    Metrics& mutable_metrics() noexcept { return metrics_; }

    // Issue #1477: test-only accessor for jit_epoch_stale_check_total.
    [[nodiscard]] std::uint64_t test_jit_epoch_stale_check_total() const noexcept {
        return metrics_.jit_epoch_stale_check_total.load(std::memory_order_relaxed);
    }

    // Issue #1512 / #1658: strict consistency mode — unhandled opcodes
    // also bump consistency_violations (JIT cannot match interpreter).
    // #1658: **default ON** for production AI hot-swap / mutation paths.
    void set_strict_consistency_mode(bool on) noexcept { strict_consistency_mode_ = on; }
    [[nodiscard]] bool strict_consistency_mode() const noexcept { return strict_consistency_mode_; }
    // Issue #1512: record a JIT ↔ IRInterpreter side-by-side result.
    void record_consistency_result(bool match) noexcept;
    // Issue #1658: force a consistency check for CI/debug — returns true
    // iff consistency_violations == 0 (and, under strict mode, unhandled
    // has already been folded into violations on compile fail).
    [[nodiscard]] bool force_jit_consistency_check() noexcept;
    // Issue #1512: popcount of opcode_covered_mask / coverage percentage.
    [[nodiscard]] std::uint64_t opcode_coverage_count() const noexcept;
    [[nodiscard]] std::uint64_t opcode_coverage_pct() const noexcept; // 0..100
    static constexpr std::uint32_t kTrackedOpcodeCount = 55;          // matches kIROpcodeCount
    // Issue #1658: bitmask of opcodes with explicit lower() cases
    // (GuardShape|Linear*|PrimCall|EH + baseline arithmetic). 54 of the 55
    // IROpcode values are fully lowered; TopCellStore safe-deopts
    // (compile nullptr → interpreter). Popcount of this mask is 54.
    static constexpr std::uint64_t kFullyLoweredOpcodeMask = (1ull << 54) - 1ull;
    // Issue #1917: AI hot-path critical opcodes (ordinals match ir.ixx IROpcode).
    // Call=20 MakeClosure=21 Capture=22 CaptureRef=23 Apply=24
    // PrimCall=30 LinearWrap=44..RefCountOp=49 GuardShape=52
    static constexpr std::uint64_t kCriticalOpcodeMask =
        (1ull << ::aura::scale::kTwenty) | (1ull << ::aura::scale::kTwentyOne) |
        (1ull << ::aura::scale::kTwentyTwo) | (1ull << ::aura::scale::kTwentyThree) |
        (1ull << ::aura::scale::kTwentyFour) | (1ull << ::aura::scale::kThirty) | (1ull << 44) |
        (1ull << 45) | (1ull << 46) | (1ull << 47) | (1ull << ::aura::scale::kFortyEight) |
        (1ull << 49) | (1ull << 52);
    static constexpr std::uint32_t kCriticalOpcodeCount = 13;
    [[nodiscard]] static bool is_critical_opcode(std::uint32_t op) noexcept {
        return op < ::aura::scale::kBits64 && (kCriticalOpcodeMask & (1ull << op)) != 0;
    }
    // Critical-set coverage among opcodes actually seen at compile time
    // (or full critical mask if none seen): 0..100.
    [[nodiscard]] std::uint64_t critical_opcode_coverage_pct() const noexcept;
    // Issue #1516: EH opcode coverage (IsError/TryBegin/TryEnd/Raise).
    [[nodiscard]] std::uint64_t exception_opcode_coverage_count() const noexcept;
    static constexpr std::uint32_t kExceptionOpcodeCount = 4;

    // Hot-swap: replace an already-compiled function with a new version.
    // Removes the old module from the JIT dylib and compiles + links the new one.

    // Invalidate the per-function compile cache entry (and the
    // ResourceTracker module) for `name`. Call this from a
    // redefine path so the next compile() actually re-runs the
    // LLVM pipeline instead of returning a stale fn_ptr.
    void invalidate(const char* name);
    // Issue #660 follow-up: invalidate all JIT cache entries
    // whose key starts with `prefix` (e.g. "mul" → erases
    // "mul#0", "mul#1", ...). Used by cache_define on redefine
    // since the actual JIT cache keys are `name + "#" + pos`,
    // not the bare name. Without prefix-based invalidation,
    // the redefine's old compiled function pointer remains
    // in compile_fns_ and the next exec returns the old body.
    void invalidate_prefix(const char* prefix);
    // Wave2: bulk invalidate for set-code / mark_all_defines_dirty.
    // One linear-live scan + one compile_mtx_ hold clears every
    // tracker / compile_fns_ entry (O(T) not O(N·T) per define).
    // Returns number of tracker entries removed.
    std::size_t invalidate_all() noexcept;

    // Issue #1514: partial recompile request — evicts native code for
    // `name` (and name#* keys) so the next exec recompiles only the
    // dirty function, not the whole process.
    bool partial_recompile(const char* name, const std::uint32_t* dirty_block_ids,
                           std::size_t n_dirty_blocks) noexcept;

    // Issue #1522: soft batch deopt for fn_trackers_ after bridge epoch bump.
    std::size_t batch_deopt_for(const char* name, std::uint64_t current_epoch) noexcept;
    std::size_t batch_deopt_prefix(const char* prefix, std::uint64_t current_epoch) noexcept;
    [[nodiscard]] bool is_deopt_pending(const char* name) const noexcept;
    [[nodiscard]] std::uint64_t deopt_pending_count() const noexcept;
    // Issue #2050: clear deopt_pending for name (+ name#*) and re-stamp
    // capture epoch to current so render-critical soft-dirty can keep
    // previous native code while deopt throttle is active.
    std::size_t clear_deopt_pending_keep_native(const char* name,
                                                std::uint64_t current_epoch) noexcept;

    // Issue #1477: JIT-side dual-epoch fence.
    void capture_fn_epoch(const char* name, std::uint64_t bridge_epoch);
    [[nodiscard]] bool is_fn_epoch_stale(const char* name,
                                         std::uint64_t current_bridge_epoch) const;

    // Issue #1536: bulk walk of active (captured) fns after invalidate /
    // mark_define_dirty. O(C + T) where C = |fn_captured_epochs_| and
    // T = |fn_trackers_| — not O(N²). For each captured fn with
    // is_fn_epoch_stale(name, current): bump jit_epoch_stale_check_total
    // and mark matching trackers deopt_pending (deopt-on-next-apply).
    // Returns the number of stale fns found (not tracker entries).
    std::size_t walk_active_closures(std::uint64_t current_bridge_epoch) noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    mutable Metrics metrics_;
    // Issue #1512 / #1658: when true, unhandled opcodes also bump
    // consistency_violations (strict JIT↔interp parity mode).
    // #1658 mandate: default **true** (production readiness).
    bool strict_consistency_mode_ = true;
};

/// Deprecated (Issue #2477): always returns false and logs to stderr.
/// Previously wrote out_path+".ir" while returning true (misleading success).
bool emit_object(const std::string& ir_dump, const std::string& out_path);

/// Emit object file from an already-compiled IRModule.
bool emit_object_module(void* ir_module, const std::string& out_path);

/// Run backward escape analysis on flat IR instructions.
/// Fills escape_map (size = local_count). 0 = NON_ESCAPING, 1 = ESCAPED.
void run_escape_analysis(const std::vector<std::vector<FlatInstruction>>& flat_instrs,
                         uint32_t local_count, std::vector<uint8_t>& escape_map);

} // namespace aura::jit

#endif
