module;
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>
#include "core/escape_analysis.hh" // Issue #5735: 3-tier escape analysis & summaries
#include "core/fiber_context.hh"   // Issue #4716: fiber-local execution context
#include "core/perf_obs.hh"        // Issue #5720: closure allocation accounting
#include "core/request_arena.hh"   // Issue #5735: auto fiber-local arena frame pointer
#include "observability_metrics.h"
#include "value_tags.h" // kClosureIdHighBit #907
export module aura.compiler.ir_executor;
import std;
import aura.core;
import aura.core.type;
import aura.compiler.ir;
import aura.compiler.evaluator; // for EvalResult
import aura.diag;               // for Diagnostic
import aura.compiler.value;

namespace aura::compiler {

using EvalValue = types::EvalValue;

// Runtime closure value
//
// Issue #224 Cycle 2: shared_ptr-based bridge. The shared_ptr
// is a non-owning view (constructed with a no-op deleter at
// MakeClosure time) that keeps the FlatAST/StringPool alive
// as long as the closure exists — even after the lowering
// arena is reset. The arena remains the actual owner.
export struct IRClosure {
    std::uint32_t func_id = 0;
    // Issue #660 Option 1: function NAME for cross-module closure
    // identity. When func_id is out of bounds in the current module,
    // the runtime falls back to looking up the function by name.
    std::string name;
    std::vector<EvalValue> env;
    // Original tree-walker closure info for bridge (empty shared_ptr
    // = not available). See Issue #224 Cycle 2.
    std::shared_ptr<const ast::FlatAST> flat;
    std::shared_ptr<const ast::StringPool> pool;
    ast::NodeId body_id = ast::NULL_NODE;
    std::vector<std::string> params;
    // Issue #223: epoch captured from the bridge at MakeClosure
    // time. The IRExecutor / apply_closure compares this against
    // the service's bridge_epoch(); a mismatch means the bridge
    // is stale (arena reset / major mutation). The closure falls
    // back to re-parse from body_source or is invalidated.
    std::uint64_t bridge_epoch = 0;
    // Issue #1513 / #1507: EnvFrame provenance for dual-check closed
    // loop (bridge_epoch + EnvFrame version_). env_id uses UINT32_MAX
    // as NULL (matches Evaluator::NULL_ENV_ID). env_version=0 means
    // "unset / legacy" (skip version check); non-zero must be >=
    // current defuse_version_ or apply takes safe fallback.
    std::uint32_t env_id = std::numeric_limits<std::uint32_t>::max();
    std::uint64_t env_version = 0;
    // Issue #1616: SyntaxMarker + AST provenance from IRFunction /
    // ClosureBridge (0=User, 1=MacroIntroduced). Consulted by
    // ir_closure_needs_safe_fallback for hygiene-aware dispatch.
    std::uint8_t source_marker = 0;
    std::uint32_t provenance = 0;
    // Issue #2129: aggregate linear ownership stamp (0=Untracked).
    // Mirrored into AOT mangle `_lN` and apply dual-check.
    std::uint8_t linear_state = 0;
};

// Returned by run_function's Call handler to signal a new call is needed.
// The outer while loop in execute() will push a new frame and continue.
export struct PendingCall {
    const aura::ir::IRFunction* func;
    std::vector<EvalValue> args;
    std::uint32_t result_slot;
    // Issue #4459: the call's result is the caller's return value. drain
    // replaces the caller frame so per-iteration closures die with it.
    bool tail = false;
};

// Frame managed by the explicit call stack in execute().
// run_function still uses its `args` parameter (not this frame);
// the outer loop passes frame.args as the args= argument.
struct ExecFrame {
    const aura::ir::IRFunction* func = nullptr;
    std::uint32_t current_block = 0;
    std::vector<EvalValue> locals;
    std::vector<EvalValue> args;
    std::size_t resume_instr = 0;
    bool is_top_level = false;
    std::uint32_t result_slot = 0;
    // Issue #124: per-frame exception-stack depth marker. The
    // interpreter's outer exception stack (ex_stack_) is shared
    // across all call frames; this depth records where this frame
    // entered (so popping back across a function boundary
    // unwinds handlers opened in this frame, not outer frames).
    std::size_t ex_depth_at_entry = 0;
    // Issue #5735: compiler-proven fiber-local request arena frame owned by this call.
    aura::req_arena::RequestArenaFrame* auto_arena_frame = nullptr;
};

// Issue #124: per-interpreter exception stack. Each TryBegin
// pushes a frame; Raise looks up the top frame to find the
// handler block; TryEnd pops the frame. The exception payload
// (a runtime EvalValue) is stored in `payload` until the
// handler is invoked.
struct ExHandler {
    std::uint32_t handler_block = 0;
    std::uint32_t result_slot = 0;  // where to store the caught value
    std::uint32_t payload_slot = 0; // temp slot for the exception payload
};

// IR interpreter — lowered code execution with closure support
// ── Runtime reflection: closure/cell introspection ──────────────
export struct ClosureSnapshot {
    std::uint64_t id;
    std::uint32_t func_id;
    std::string func_name;
    std::vector<std::string> func_params;      // from IRFunction::params
    std::vector<std::string> func_param_types; // parameter type names (M3 §8.2)
    std::string func_return_type;              // return type name (M3 §8.2)
    std::vector<std::string> func_free_vars;   // from IRFunction::free_vars
    std::vector<EvalValue> env;
};

export struct CellSnapshot {
    std::uint64_t id;
    EvalValue value;
};

// ── Evaluation strategy (flambda-style) ─────────────────────────
export struct EvalStrategy {
    bool enable_inlining = true;
    bool enable_specialization = false;
    int max_unroll = 3;
    bool verbose_inspect = false;
};

// (#111) Bundles everything the IR interpreter needs from the
// surrounding state (Primitives table, TypeRegistry, optional
// metrics). The interpreter holds a reference to the context;
// the caller is responsible for keeping the context alive for
// the interpreter's lifetime. This replaces the previous design
// where the interpreter held separate `Primitives&` + `TypeRegistry*`
// fields, which made reference invalidation easy to trigger via
// the surrounding session/evaluator being modified mid-execution.
//
// Future fields (escape_maps, EvalStrategy, etc.) belong in this
// struct so all IR-runtime state has a single lifetime owner.
export struct IRContext {
    Primitives& primitives; // non-const: ConstString mutates string_heap
    const aura::core::TypeRegistry* type_registry = nullptr;
    CompilerMetrics* metrics = nullptr;
    // Issue #272 Cycle 3: optional evaluator for TopCellLoad (value defines).
    Evaluator* evaluator = nullptr;
    // Issue #684: optional SoA instruction_dirty_ probe (block, instr_idx).
    std::function<bool(std::uint32_t, std::size_t)> is_instruction_dirty_fn;
    // Issue #4715 residual: a Call whose callee is a closure id THIS
    // interpreter does not own (another define's publication, or a runtime
    // mint of a replaced interpreter) has no row in runtime_closures_, and
    // apply_closure cannot resolve IR-namespace ids. The service owns that
    // cross-binding resolution (#4450 / #4712 / #4753); when wired, the
    // Call arm hands the id over instead of failing the body.
    std::function<std::optional<types::EvalValue>(std::uint64_t, std::span<const types::EvalValue>)>
        dispatch_closure_fn;
    // Issue #5491: native tier dispatch for a hot IR function. The service
    // installs it once a body has been compiled (exact guards inside); the
    // Call arm prefers the native result and falls back to the interpreter
    // when the hook is unset or answers nullopt. self_word is the callee
    // closure value (the #4682 self-call guard compares against it).
    std::function<std::optional<types::EvalValue>(std::uint32_t, types::EvalValue,
                                                  std::span<const types::EvalValue>,
                                                  std::span<const types::EvalValue>)>
        native_func_fn;

    // References must be bound at construction. The caller passes
    // the primitives reference; type_registry and metrics are
    // optional. The IRContext is typically stack-allocated inside
    // cs.eval(), with lifetime matching the IRInterpreter's.
    IRContext(Primitives& p, const aura::core::TypeRegistry* t = nullptr,
              CompilerMetrics* m = nullptr, Evaluator* eval = nullptr)
        : primitives(p)
        , type_registry(t)
        , metrics(m)
        , evaluator(eval) {}
};

export class IRInterpreter {
public:
    // The IR interpreter holds a reference to an IRContext that
    // bundles all the external state the IR runtime needs. The
    // caller must keep the context alive for the interpreter's
    // lifetime (typically: the context is owned by the Evaluator /
    // CompilerService, and the interpreter is a short-lived local
    // in cs.eval).
    //
    // Backward-compat: the 2/3-arg constructors wrap the legacy
    // (module, primitives, types) signature by building a transient
    // IRContext on the stack. The legacy code uses stack-locals so
    // the context lifetime extends to the interpreter's destruction.
    // The IR interpreter holds a reference to an IRContext that
    // bundles all the external state the IR runtime needs. The
    // caller must keep the context alive for the interpreter's
    // lifetime (typically: the context is stack-allocated inside
    // cs.eval, with lifetime matching the IRInterpreter's).
    explicit IRInterpreter(const aura::ir::IRModule& mod, IRContext& ctx)
        : module_(mod)
        , context_(ctx) {}

    // Issue #62 Iter 1: attach a metrics struct. Optional so the
    // existing test code that constructs IRInterpreter with two args
    // keeps working. When set, hot paths increment counters for
    // --evo-explain and AuraQuery.
    void set_metrics(CompilerMetrics* m) { context_.metrics = m; }

    // Issue #4715: the JIT closure bridge reaches an interpreter through
    // active_instance() without the service's binding handle. Route a
    // foreign id through the context dispatcher (the service), which pins
    // the binding and takes its park-aware execution lock; fall back to the
    // local runtime closures when the dispatcher does not own the id.
    EvalResult call_closure_via_dispatch(std::uint64_t closure_id, std::span<const EvalValue> args);

    // Execute the top-level function and return result
    EvalResult execute();
    // Issue #4600 §2 (phase 2): frame-state deopt resume. A JIT guard exit
    // spilled the live IR locals and a resume point; this entry pushes an
    // ExecFrame at (block, instr) — the exact re-entry #2292 built for
    // post-PendingCall resumes — and drains it as a top-level frame. The
    // frame runs to Return; the result is the deopting native call's value.
    // `args` matters only for entry-block resumes before the Arg ops
    // (block == entry && instr == 0); mid-body resumes pass an empty span.
    // `locals` must be sized >= func.local_count (pad with make_void()
    // beyond the spilled region — never shrink it).
    EvalResult resume_deopt_frame(const aura::ir::IRFunction& func, std::uint32_t block,
                                  std::size_t instr, std::vector<EvalValue> locals,
                                  std::span<const EvalValue> args);

    // Issue #4600 §3: the innermost interpreter executing a frame on this
    // thread, or nullptr. A deopt resume of a frame whose spilled values
    // carry cell / closure ids MUST run on the instance that minted them —
    // cell_heap_ and runtime_closures_ are per-instance, so a fresh
    // interpreter cannot resolve a resumed frame's captures (it degrades
    // every CellGet to void and the body then calls a non-procedure).
    // Issue #4716: fiber-local active interpreter (was a bare
    // thread_local, which stranded the deopt-resume target when the frame
    // set yielded and resumed on another worker — #4600 / #4617).
    static IRInterpreter* active_instance() noexcept { return t_active(); }
    [[nodiscard]] const aura::ir::IRModule* module_ptr() const noexcept { return &module_; }

    // Issue #272: invoke a runtime closure by id (full IR path).
    EvalResult call_closure(std::uint64_t closure_id, std::span<const EvalValue> args);

    // Issue #4357: each interpreter starts at kClosureIdHighBit. Persistent
    // define bindings share one owner map, so the service hands out a
    // disjoint id range before execute().
    // Issue #4450: move the cursor forward to the global high-water so a
    // call-time mint does not reuse an id already handed to the next define.
    // Issue #4584: never move it backwards. A filter/map predicate re-enters
    // dispatch on this same interpreter before the outer call has published,
    // and assigning the stale global reused a live id. The next MakeClosure
    // then overwrote the callee, so the second call ran the previous define.
    void set_next_closure_id(std::uint64_t id) noexcept {
        if (id > next_closure_id_)
            next_closure_id_ = id;
    }
    [[nodiscard]] std::uint64_t next_closure_id() const noexcept { return next_closure_id_; }
    // Issue #4764: mint from a shared cursor. A persistent define's
    // interpreter used to publish its advanced cursor only after the call
    // returned, so a callee define dispatched DURING the call (k5 passes an
    // inline lambda to cnt) re-minted the same id for its named-let loop and
    // the callback call ran the loop. With a shared cursor every MakeClosure
    // claims its id from the service-wide source immediately.
    void set_shared_closure_cursor(std::atomic<std::uint64_t>* c) noexcept {
        shared_closure_cursor_ = c;
    }
    [[nodiscard]] std::uint64_t mint_closure_id() noexcept {
        aura::perf_obs::record_alloc(aura::perf_obs::AllocType::Closure, 96);
        if (shared_closure_cursor_ == nullptr)
            return next_closure_id_++;
        auto cur = shared_closure_cursor_->load(std::memory_order_acquire);
        std::uint64_t id = 0;
        do {
            id = cur > next_closure_id_ ? cur : next_closure_id_;
        } while (!shared_closure_cursor_->compare_exchange_weak(
            cur, id + 1, std::memory_order_acq_rel, std::memory_order_acquire));
        next_closure_id_ = id + 1;
        return id;
    }

    // ── Runtime reflection API ─────────────────────────────────
    // Inspect a single closure by id
    std::optional<ClosureSnapshot> inspect_closure(std::uint64_t closure_id) const;

    // List all active closures
    std::vector<ClosureSnapshot> list_closures() const;

    // Get closure type as string (M3 §8.2 runtime introspection)
    std::string type_of_closure(std::uint64_t closure_id) const;

    // List all active mutable cells
    std::vector<CellSnapshot> list_cells() const;

    // One cell by id (O(1), no snapshot allocation). The tree-walker
    // closure bridge uses this to resolve an IR cell capture before binding
    // it into its Env; list_cells() per callback would be O(cells).
    [[nodiscard]] std::optional<EvalValue> inspect_cell(std::uint64_t id) const {
        if (id < cell_heap_.size())
            return cell_heap_[id];
        return std::nullopt;
    }
    // Issue #5640: a native frame in an OSR-handoff chain writes a
    // captured cell through the runtime cell_set bridge.
    [[nodiscard]] bool store_cell(std::uint64_t cell_id, EvalValue value) {
        if (cell_id >= cell_heap_.size())
            return false;
        cell_heap_[cell_id] = value;
        return true;
    }
    // Issue #5643: a mid-body JIT frame-deopt spill of a promoted cell
    // carries the cell CONTENT. Materialize a real interpreter cell so the
    // resumed frame's CellGet sees the same contents the native alloca had.
    [[nodiscard]] EvalValue make_cell_value(EvalValue content) {
        const auto cell_id = alloc_cell();
        cell_heap_[cell_id] = content;
        return types::make_cell(cell_id);
    }

    // Get/set evaluation strategy
    const EvalStrategy& strategy() const { return strategy_; }
    void set_strategy(const EvalStrategy& s) { strategy_ = s; }

    // Strict mode: runtime type assertions based on IR instruction type_id
    void set_strict_mode(bool s) { strict_mode_ = s; }
    bool strict_mode() const { return strict_mode_; }

    // Escape analysis: set per-function escape maps (0=NoEscape, 1=Escape, 2=FiberLocal).
    void set_escape_maps(std::vector<std::vector<std::uint8_t>> maps) {
        escape_maps_ = std::move(maps);
    }
    void set_escape_summaries(std::vector<aura::escape::FuncEscapeSummary> summaries) {
        escape_summaries_ = std::move(summaries);
    }
    bool has_escape_info() const { return !escape_maps_.empty(); }

    // Counters
    std::size_t closure_count() const { return runtime_closures_.size(); }
    std::size_t cell_count() const { return cell_heap_.size(); }
    // Issue #4450: ownership probe — true iff this interpreter minted (and
    // still holds) the closure id. dispatch_ir_define_closure consults it
    // so runtime-minted (escaping) closures route to their defining
    // interpreter, and unknown cids deny instead of aliasing another define.
    [[nodiscard]] bool owns_runtime_closure(std::uint64_t closure_id) const {
        return runtime_closures_.count(closure_id) != 0;
    }
    // Thread-safe ownership probe for foreign fibers consulting a temporary
    // closure bridge; the full closure map is mutated by the owner thread.
    [[nodiscard]] bool owns_runtime_closure_any_thread(std::uint64_t closure_id) const {
        const std::scoped_lock runtime_owned_lock(runtime_owned_mu_);
        return runtime_owned_ids_.contains(closure_id);
    }
    void note_runtime_closure_minted(std::uint64_t closure_id) {
        const std::scoped_lock runtime_owned_lock(runtime_owned_mu_);
        runtime_owned_ids_.insert(closure_id);
    }
    void note_runtime_closure_erased(std::uint64_t closure_id) {
        const std::scoped_lock runtime_owned_lock(runtime_owned_mu_);
        runtime_owned_ids_.erase(closure_id);
    }
    // Issue #4450: strict runtime-mint probe — true iff the id was minted
    // by MakeClosure while executing a CALL of a bound define (an escaping
    // lambda). Bind-time execute() mints belong to their binding's own
    // lifetime and must NOT be routed by the service's dispatch fallback:
    // after a workspace restore / rebind a bind-mint is stale, and the
    // stale call must deny (#4349), not resurrect through runtime_closures_.
    [[nodiscard]] bool owns_runtime_mint(std::uint64_t closure_id) const {
        return runtime_minted_ids_.count(closure_id) != 0;
    }

    // Issue #682: active-frame probe + GC root export for compiler
    // IRClosure coordination during invalidate / hot-swap.
    [[nodiscard]] bool has_active_frames() const noexcept { return !call_stack_.empty(); }
    void collect_active_gc_roots(std::vector<std::int64_t>& closure_roots_out,
                                 std::uint64_t current_bridge_epoch) const;

    // Issue #601: live-closure walk for proactive refresh on
    // invalidate_function. Iterates every entry in runtime_closures_
    // and invokes `cb(closure_id, IRClosure&)` so the caller can
    // inspect / mutate bridge_epoch in place. Returns the number of
    // closures visited. Same data-race contract as collect_active_gc_roots
    // / list_closures (uint64_t-aligned reads/writes are atomic on the
    // supported targets; the closure object mutation is best-effort
    // with respect to concurrent apply_closure — same as the
    // existing list_closures path).
    template <std::invocable<std::uint64_t, IRClosure&> F>
    std::size_t walk_runtime_closures(F&& cb) {
        std::size_t visited = 0;
        for (auto& entry : runtime_closures_) {
            cb(entry.first, entry.second);
            ++visited;
        }
        return visited;
    }

private:
    // Result of run_function: either an EvalResult (Return/error) or PendingCall (need to push
    // frame)
    using RunResult = std::variant<EvalResult, PendingCall>;

    // Execute a specific function with given args (backward compat wrapper)
    EvalResult execute_function(const aura::ir::IRFunction& func, std::span<const EvalValue> args);


    // Step through instructions. Returns RunResult:
    //   - EvalResult on Return/error
    //   - PendingCall on Call/Apply (outer loop will push new frame and continue)
    RunResult run_function(const aura::ir::IRFunction& func, std::vector<EvalValue>& locals,
                           std::span<const EvalValue> args);

    // Pop frames above `base`. A reentrant call_closure keeps the caller's
    // frames: clear() used to drop them, and the outer pop_back aborted
    // (NDEBUG: free(): invalid pointer).
    EvalResult drain_call_stack(std::size_t base);

    // Build a snapshot from runtime closure data
    ClosureSnapshot make_snapshot(std::uint64_t id, const IRClosure& closure) const;

    // Runtime type assertion: check if runtime value matches IR type_id
    // Returns nullopt on match, or a diagnostic on mismatch (strict mode only)
    std::optional<aura::diag::Diagnostic>
    check_runtime_type(std::uint32_t type_id, const EvalValue& val, std::string_view context);

    // Map runtime EvalValue to type tag (for type assertion)
    static std::optional<aura::core::TypeTag> value_type_tag(const EvalValue& val);

    const aura::ir::IRModule& module_;
    // (#111) The IR context bundles the external state the interpreter
    // needs (Primitives, TypeRegistry, metrics). The interpreter
    // holds a reference; the caller is responsible for the context's
    // lifetime. `legacy_context_` is the stack-local IRContext built
    // by the legacy 3-arg constructor, used when the 2-arg
    // `IRContext&` ctor is not used. `context_` always aliases one
    // of the two; both are valid for the interpreter's lifetime.
    IRContext& context_;
    EvalStrategy strategy_;
    bool strict_mode_ = false;
    // Issue #62 Iter 1: optional pointer to the compiler-wide
    // metrics struct. Hot paths check it before incrementing.
    // Now stored inside IRContext; kept here for ABI compat.
    CompilerMetrics* metrics_ = nullptr;

    // Per-instance closure storage
    std::uint64_t next_closure_id_ = aura::compiler::types::make_ir_closure_id(0); // #907/#4502
    std::atomic<std::uint64_t>* shared_closure_cursor_ = nullptr;                  // #4764
    std::unordered_map<std::uint64_t, IRClosure> runtime_closures_;
    mutable std::mutex runtime_owned_mu_;
    std::unordered_set<std::uint64_t> runtime_owned_ids_;
    // Issue #4450: subset of runtime_closures_ minted while executing a
    // call (see owns_runtime_mint). in_runtime_call_ is RAII-set by
    // call_closure; execute() (define binding) leaves it false.
    std::unordered_set<std::uint64_t> runtime_minted_ids_;
    bool in_runtime_call_ = false;
    // Issue #4620: the drain hit the call-depth limit (the IR call
    // stack is a heap deque, so an unbounded non-tail recursion used
    // to grow the heap until the kernel OOM-killed the process). The
    // service's bridge turns a call_closure failure into nullopt, so
    // call_closure parks the depth message in the channel the arity
    // error uses (#4467) - the tree-walker then reports the real
    // cause instead of "eval_flat: invalid closure".
    bool depth_exceeded_ = false;
    // Issue #4357: a cached-define reference lowers to MakeClosure on every
    // evaluation. A 3000-step loop therefore kept 3000 empty-env closures,
    // and the next rebind paid to destroy them. Same function, no captures:
    // one id is enough.
    std::unordered_map<std::uint32_t, std::uint64_t> empty_env_closure_by_func_;

    // Per-instance mutable cell heap (for letrec)
    // Issue #892: dense vector indexed by sequential id (id 0 unused).
    std::uint64_t next_cell_id_ = 1;
    std::vector<EvalValue> cell_heap_;

    // Issue #4600 §3: active-instance chain for resume_deopt_frame. Set by
    // drain_call_stack (the single place frames execute), so a JIT deopt
    // host invoked from inside a running frame sees its owner.
    // Issue #4716: the slot lives in the running fiber's execution
    // context (core/fiber_context.hh); a plain thread gets its per-thread
    // fallback context, so non-fiber semantics are unchanged.
    static IRInterpreter*& t_active() noexcept;
    struct ActiveInstanceGuard {
        IRInterpreter* prev = nullptr;
        explicit ActiveInstanceGuard(IRInterpreter* self) noexcept
            : prev(t_active()) {
            t_active() = self;
        }
        ~ActiveInstanceGuard() { t_active() = prev; }
        ActiveInstanceGuard(const ActiveInstanceGuard&) = delete;
        ActiveInstanceGuard& operator=(const ActiveInstanceGuard&) = delete;
        ActiveInstanceGuard(ActiveInstanceGuard&&) = delete;
        ActiveInstanceGuard& operator=(ActiveInstanceGuard&&) = delete;
    };

    // M4 Linear ownership runtime heap
    // Issue #892: dense vector; live==false means erased/tombstone.
    // Issue #1659: tombstone + ref_count coordinate with invalidate /
    // mutation_epoch / Arena reset so post-mutate use-after-move and
    // double-drop are safe (no UB) — pairs with EnvFrame
    // bindings_linear_ownership_state_ + force_drop (bridge_epoch=0).
    struct LinearEntry {
        EvalValue value;
        std::size_t ref_count = 0;
        bool live = false;
    };
    std::uint64_t next_linear_id_ = 1;
    std::vector<LinearEntry> linear_heap_;
    // Issue #6061/#6062: per-cell ownership state (keyed by runtime cell_id,
    // cleared on alloc_cell reuse and Linear set!). Non-cell parameters are
    // tracked per call frame inside execute_function.
    struct LinearBorrowCount {
        std::uint32_t imm = 0;
        std::uint32_t mut = 0;
    };
    std::unordered_set<std::uint64_t> linear_moved_cells_;
    std::unordered_map<std::uint64_t, LinearBorrowCount> linear_borrowed_cells_;

    // Issue #4608: the IR keeps NO index-parallel copy of the string
    // heap. The evaluator's heap (primitives.string_heap()) is the only
    // string store: a copy would go stale when the reclaim releases a
    // slot and the next mint re-uses it. The IR reads the content from
    // the evaluator heap wherever it needs it.

    // Issue #2573: intern ConstString by IRModule string_pool index.
    // Without this, each execution of ConstString push_back'd a fresh
    // copy into primitives.string_heap() — hot loops
    // with body literals grew O(iterations). Same pool index always
    // has the same content for the bound module_; cache the EvalValue
    // (prim_heap index) and reuse. Miss materializes once.
    std::unordered_map<std::uint32_t, EvalValue> const_string_cache_;
    // Issue #4321: keyword literals share the string pool index with a
    // string of the same text (add_string dedups). Cache them apart so
    // ":find" the string and :find the keyword do not alias.
    std::unordered_map<std::uint32_t, EvalValue> const_keyword_cache_;
    // Issue #4727: ConstString operands[2]==2 is a symbol atom. Cached apart
    // from strings/keywords: the value is make_symbol(symbol-table slot), not
    // a string-heap index. Identity is the evaluator-global table's, so a
    // name compiled in two modules (or a workspace layer) still compares eq?.
    std::unordered_map<std::uint32_t, EvalValue> const_symbol_cache_;

    // Explicit call stack: replaces C++ recursion for closure calls.
    // deque so a nested call_closure can push while run_function still
    // holds a reference to an outer frame's locals.
    std::deque<ExecFrame> call_stack_;

    // Issue #124: exception stack. TryBegin pushes a frame; Raise
    // unwinds to the top frame's handler_block; TryEnd pops.
    // Shared across all call frames (the per-frame ex_depth_at_entry
    // marker handles frame-local scoping on return).
    std::vector<ExHandler> ex_stack_;

    // Issue #4896: kept as the call-site hook. Statement-position refusals
    // leave the entry as error values (#4899); this no longer rewrites them
    // into diagnostics, so an expression-position refusal stays a value.
    [[nodiscard]] std::optional<aura::diag::Diagnostic>
    effect_deny_diagnostic(const EvalValue& v) const;

    // Per-function escape maps & inter-procedural summaries from IR escape analysis.
    // escape_maps_[func_id][slot]: 0=NoEscape, 1=Escape, 2=FiberLocal (#5735).
    std::vector<std::vector<std::uint8_t>> escape_maps_;
    std::vector<aura::escape::FuncEscapeSummary> escape_summaries_;

    // Issue #4459: reclaim unreachable IR closures / cells at an instruction
    // boundary once this many capturing closures or cells have been minted
    // (or the evaluator has minted that many pairs / vectors).
    static constexpr std::uint32_t kFileReclaimAllocs = 128;
    void note_reclaim_alloc() noexcept { ++allocs_since_reclaim_; }
    void maybe_reclaim_unreachable();
    // Issue #4816: sweep now (no trigger); true = ran, false = stood down.
    bool reclaim_unreachable_now();
    static const std::vector<EvalValue>* ir_env_thunk(void* ctx, std::uint64_t id);
    [[nodiscard]] const std::vector<EvalValue>* ir_closure_env_for_reclaim(std::uint64_t id) const;
    [[nodiscard]] std::uint64_t alloc_cell();
    std::uint32_t allocs_since_reclaim_ = 0;
    bool reclaiming_ = false;
    // Issue #4747: nesting depth of drain_call_stack on THIS interpreter. Body
    // state, not thread state (a body can yield inside IR and resume elsewhere);
    // the process-global aura_ir_active_drains count is driven from it.
    std::atomic<int> drain_depth_{0};
    std::vector<std::uint64_t> cell_reuse_;
    std::vector<std::uint8_t> cell_on_freelist_;
};

} // namespace aura::compiler
