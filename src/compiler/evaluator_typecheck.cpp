// evaluator_typecheck.cpp — P1-j: inline typecheck helpers
// aura.compiler.evaluator module partition.
module;
#include "core/scale_constants.hh"
#include <optional>
#include <cstdlib>
#include <cstdio>
#include "observability_metrics.h"
#include "rebind_phase_stats.h"              // per-phase rebind timing (opt-in)
#include "typed_mutation_audit.h"            // Issue #1614 / #2145 invariant audit + hard-gate
#include "security_capabilities.h"           // aura_fiber_current_id
#include "mutate_type_gate.hh"               // Issue #2219 Soft/Hard post-mutate type gate
#include "compiler/castop_density_policy.hh" // Issue #3699: density streak gate reject pending
#include "coercion_provenance_policy.hh"     // Issue #2221 require_blame_complete_on_commit
#include "core/sandbox.hh"                   // Issue #2145 Strict sandbox hard-gate
#include "core/transparent_string_hash.hh" // C++20 heterogeneous-lookup hash for std::unordered_map<std::string, V>
#include "linear_occurrence_mutate_stats.h" // Issue #2144 / #747
#include "ownership_escape_lowering_gate.h" // Issue #2309: aura_escape_move_gate_clear + rollback counter
#include "match_scan_bound.h"
#include "core/ownership.hh" // #4936 opaque_ptr
#include "core/runtime_config.hh"
module aura.compiler.evaluator;
import std;
import aura.core.ast;
import aura.core.type;
import aura.compiler.type_checker;
import aura.compiler.coercion_map;
import aura.compiler.dirty_propagation; // Issue #2610: type_ir_union_cone_nonempty
import aura.compiler.value;
import aura.diag;
namespace aura::compiler {
using types::EvalValue;
// Issue #918 Phase 1: explicit using-declarations (no `using namespace`).
using types::as_bool;
using types::as_cell_id;
using types::as_closure_id;
using types::as_float;
using types::as_hash_idx;
using types::as_int;
using types::as_pair_idx;
using types::as_primitive_slot;
using types::as_string_idx;
using types::as_vector_idx;
using types::EvalValue;
using types::is_bool;
using types::is_cell;
using types::is_closure;
using types::is_error;
using types::is_float;
using types::is_hash;
using types::is_int;
using types::is_pair;
using types::is_primitive;
using types::is_string;
using types::is_vector;
using types::is_void;
using types::make_bool;
using types::make_cell;
using types::make_closure;
using types::make_error;
using types::make_float;
using types::make_hash;
using types::make_int;
using types::make_pair;
using types::make_primitive;
using types::make_string;
using types::make_vector;
using types::make_void;
// Issue #918
using aura::diag::Diagnostic;
using aura::diag::ErrorKind;
// Issue #107 part 4 / #1769: inline typecheck helpers. Caller MUST
// hold workspace_mtx_ (shared or unique). Never throw out — catch,
// bump inline_typecheck_exception_total, return failure so fuzzer
// and MutationBoundaryGuard call sites cannot skip RAII cleanup.
namespace {
    void bump_inline_typecheck_exception(void* metrics) noexcept {
        if (!metrics)
            return;
        static_cast<CompilerMetrics*>(metrics)->inline_typecheck_exception_total.fetch_add(
            1, std::memory_order_relaxed);
    }
    // Issue #4397: type checker cannot import the evaluator. Report whether
    // `name` is in this process's primitive table so an unregistered checker
    // signature falls back to Dynamic instead of UnboundVariable.
    bool prim_name_registered(const void* ctx, std::string_view name) noexcept {
        if (!ctx || name.empty())
            return false;
        const auto* prims = static_cast<const Primitives*>(ctx);
        return prims->slot_for_name(name) < prims->slot_count();
    }
    // Issue #5090: names a workspace (require)/(import) would bind. The
    // load is the same one runtime require uses (cached after the first
    // hit). Names are for the typecheck host set only — top_ is not
    // mutated. A nested typecheck during the load does not re-enter.
    // `modules` is the evaluator's module table (private); the caller
    // passes it so this helper stays outside the class.
    template <class Load>
    void append_workspace_require_names(Load&& load, const std::vector<Env*>& modules,
                                        aura::ast::FlatAST& flat, aura::ast::StringPool& pool,
                                        std::vector<std::string>& out) {
        static thread_local int depth = 0;
        if (depth > 0)
            return;
        struct Depth {
            int& d;
            explicit Depth(int& x)
                : d(x) {
                ++d;
            }
            ~Depth() { --d; }
            Depth(const Depth&) = delete;
            Depth& operator=(const Depth&) = delete;
        } guard{depth};
        auto add_name = [&](const std::string& name, const std::string& prefix) {
            if (name.empty() || name[0] == '@' || name[0] == '_' || name[0] == ':')
                return;
            out.push_back(name);
            if (!prefix.empty())
                out.push_back(prefix + name);
        };
        for (aura::ast::NodeId id = 0; id < flat.size(); ++id) {
            if (flat.is_free_slot(id))
                continue;
            const auto v = flat.get(id);
            if (v.tag != aura::ast::NodeTag::Call || v.children.empty())
                continue;
            const auto callee_id = v.child(0);
            if (callee_id == aura::ast::NULL_NODE || callee_id >= flat.size() ||
                flat.is_free_slot(callee_id))
                continue;
            const auto callee = flat.get(callee_id);
            if (callee.tag != aura::ast::NodeTag::Variable ||
                callee.sym_id == aura::ast::INVALID_SYM)
                continue;
            const auto cname = pool.resolve(callee.sym_id);
            if (cname != "require" && cname != "import")
                continue;
            bool bare = false;
            std::vector<std::string> paths;
            for (std::size_t ci = 1; ci < v.children.size(); ++ci) {
                const auto arg_id = v.child(ci);
                if (arg_id == aura::ast::NULL_NODE || arg_id >= flat.size() ||
                    flat.is_free_slot(arg_id))
                    continue;
                const auto arg = flat.get(arg_id);
                if (arg.sym_id == aura::ast::INVALID_SYM)
                    continue;
                const auto text = std::string(pool.resolve(arg.sym_id));
                if (text.empty())
                    continue;
                if (arg.tag == aura::ast::NodeTag::Variable &&
                    (text == "all:" || text.back() == ':')) {
                    if (text == "all:")
                        bare = true;
                    continue;
                }
                if (arg.tag == aura::ast::NodeTag::LiteralString ||
                    arg.tag == aura::ast::NodeTag::Variable)
                    paths.push_back(text);
            }
            for (const auto& path : paths) {
                const auto mod_val = load(path);
                if (!types::is_module(mod_val))
                    continue;
                const auto idx = types::as_module_idx(mod_val);
                if (idx >= modules.size() || modules[idx] == nullptr)
                    continue;
                std::string prefix;
                if (!bare) {
                    const auto slash = path.rfind('/');
                    auto base = slash == std::string::npos ? path : path.substr(slash + 1);
                    if (base.size() > 5 && base.ends_with(".aura"))
                        base.resize(base.size() - 5);
                    prefix = base + ":";
                }
                auto* env = modules[idx];
                for (const auto& b : env->bindings())
                    add_name(b.first, prefix);
                for (const auto& b : env->bindings_with_names())
                    add_name(b.first, prefix);
                for (const auto& v : env->export_views()) {
                    if (!v.table || v.table->detached.load(std::memory_order_acquire))
                        continue;
                    for (const auto& e : v.table->entries)
                        add_name(e.name, v.prefix);
                }
            }
        }
    }
} // namespace
void Evaluator::snapshot_mutation_type_baseline() {
    // Issue #5321: fingerprint the diagnostics of the PRE-mutation workspace so
    // the delta proof can tell an inherited ground join from a new failure.
    if (::std::getenv("AURA_MUTATE_DIAG_SCOPE") == nullptr)
        return;
    if (!workspace_flat_ || !workspace_pool_)
        return;
    try {
        auto& treg = *static_cast<aura::core::TypeRegistry*>(ensure_type_registry());
        // Check a copy so the live flat keeps its dirty bits / node types.
        aura::ast::FlatAST snapshot = *workspace_flat_;
        aura::ast::StringPool pool_snapshot = *workspace_pool_;
        TypeChecker tc(treg);
        if (compiler_metrics_)
            tc.set_metrics(compiler_metrics_);
        aura::diag::DiagnosticCollector diags;
        tc.infer_flat(snapshot, pool_snapshot, snapshot.root, diags);
        pre_mutation_diag_baseline_.clear();
        for (const auto& d : diags.diagnostics())
            ++pre_mutation_diag_baseline_[TypeChecker::diag_fingerprint(d)];
        if (::std::getenv("AURA_GATE_TRACE") != nullptr)
            std::fprintf(stderr, "[gate] pre-mutation baseline diags=%zu unique=%zu\n",
                         diags.diagnostics().size(), pre_mutation_diag_baseline_.size());
        if (::std::getenv("AURA_GATE_TRACE") != nullptr) {
            for (const auto& d : diags.diagnostics())
                std::fprintf(stderr, "[gate]  base msg=%s\n", d.message.c_str());
        }
    } catch (...) {
        // [SILENCE-PRIM] Baseline is best-effort: on failure the delta stays fail-closed.
    }
}
std::string Evaluator::run_typecheck_no_lock() {
    try {
        if (!workspace_flat_ || !workspace_pool_)
            return std::string("no workspace");
        auto& treg = *static_cast<aura::core::TypeRegistry*>(ensure_type_registry());
        // Issue #2220: prefer long-lived TypeChecker.
        TypeChecker* tc_ptr = static_cast<TypeChecker*>(ensure_typechecker());
        std::unique_ptr<TypeChecker> stack_tc;
        if (!tc_ptr) {
            stack_tc = std::make_unique<TypeChecker>(treg);
            tc_ptr = stack_tc.get();
            if (compiler_metrics_)
                tc_ptr->set_metrics(compiler_metrics_);
            if (!declared_type_sigs_.empty()) {
                std::unordered_map<std::string, std::string, aura::core::TransparentStringHash,
                                   std::equal_to<>>
                    sig_map;
                std::unordered_map<std::string, std::string, aura::core::TransparentStringHash,
                                   std::equal_to<>>
                    mod_src_map;
                for (auto& [name, decl] : declared_type_sigs_) {
                    sig_map[name] = decl.type_str;
                    if (!decl.module_file.empty())
                        mod_src_map[name] = decl.module_file;
                }
                tc_ptr->inject_type_sigs(sig_map, mod_src_map);
            }
        }
        auto& tc = *tc_ptr;
        // Issue #4397: persistent and stack checkers both see the primitive table.
        tc.set_registered_prim_probe(&prim_name_registered, &primitives_);
        aura::diag::DiagnosticCollector diag;
        auto result =
            tc.infer_flat(*workspace_flat_, *workspace_pool_, workspace_flat_->root, diag);
        workspace_flat_->clear_all_dirty();
        if (compiler_metrics_) {
            auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
            m->typecheck_persistent_cs_cache_hits.store(tc.stats().cs_cache_hits,
                                                        std::memory_order_relaxed);
        }
        std::string out = "type: " + treg.format_type(result) + "\n";
        auto all_diags = diag.diagnostics();
        if (all_diags.empty()) {
            out += "no errors\n";
        } else {
            out += "diagnostics:\n";
            for (auto& d : all_diags) {
                out += "  [" + std::to_string(static_cast<int>(d.kind)) + "] " + d.format() + "\n";
            }
        }
        return out;
    } catch (const std::exception& e) {
        // [SILENCE-PRIM-#1769] convert throw → diagnostic string for fuzzer.
        bump_inline_typecheck_exception(compiler_metrics_);
        return std::string("typecheck exception: ") + e.what();
    } catch (...) {
        // [SILENCE-PRIM-#1769] unknown throw → failure string.
        bump_inline_typecheck_exception(compiler_metrics_);
        return "typecheck exception";
    }
}
bool Evaluator::run_typecheck_no_lock_bool() {
    // Same as the string version but returns pass/fail directly
    // without formatting. Cheaper for hot fuzzer loops.
    //
    // Issue #116: this is called from the fuzzy/evolutionary loop
    // (compute_fitness), which then `eval`s the workspace. The
    // workspace must be lowering-ready, so we apply the deferred
    // CoercionMap before returning.
    try {
        if (!workspace_flat_ || !workspace_pool_)
            return true;
        auto& treg = *static_cast<aura::core::TypeRegistry*>(ensure_type_registry());
        // Issue #2220: prefer long-lived TypeChecker.
        TypeChecker* tc_ptr = static_cast<TypeChecker*>(ensure_typechecker());
        std::unique_ptr<TypeChecker> stack_tc;
        if (!tc_ptr) {
            stack_tc = std::make_unique<TypeChecker>(treg);
            tc_ptr = stack_tc.get();
            if (compiler_metrics_)
                tc_ptr->set_metrics(compiler_metrics_);
            if (!declared_type_sigs_.empty()) {
                std::unordered_map<std::string, std::string, aura::core::TransparentStringHash,
                                   std::equal_to<>>
                    sig_map;
                std::unordered_map<std::string, std::string, aura::core::TransparentStringHash,
                                   std::equal_to<>>
                    mod_src_map;
                for (auto& [name, decl] : declared_type_sigs_) {
                    sig_map[name] = decl.type_str;
                    if (!decl.module_file.empty())
                        mod_src_map[name] = decl.module_file;
                }
                tc_ptr->inject_type_sigs(sig_map, mod_src_map);
            }
        }
        auto& tc = *tc_ptr;
        // Issue #4397: persistent and stack checkers both see the primitive table.
        tc.set_registered_prim_probe(&prim_name_registered, &primitives_);
        aura::diag::DiagnosticCollector diag;
        tc.infer_flat(*workspace_flat_, *workspace_pool_, workspace_flat_->root, diag);
        // Issue #116: apply deferred coercions — the caller (fuzzer
        // loop) will then `eval` the workspace via compute_fitness,
        // which needs CoercionNodes present for the IR generator.
        {
            auto cm = tc.take_coercions();
            if (!cm.empty()) {
                // Issue #1425: identity elision at CoercionMap apply.
                aura::compiler::DeadCoercionAstStats dce_stats;
                aura::compiler::apply_coercion_map(*workspace_flat_, cm, &dce_stats, &cm);
                // Issue #1615: post-coercion linear revalidation.
                if (compiler_metrics_) {
                    auto& treg2 = *static_cast<aura::core::TypeRegistry*>(ensure_type_registry());
                    (void)aura::compiler::revalidate_linear_after_coercion(
                        *workspace_flat_, *workspace_pool_, treg2, cm, nullptr, compiler_metrics_);
                }
                if (compiler_metrics_ && dce_stats.eliminated > 0) {
                    auto* m = static_cast<struct CompilerMetrics*>(compiler_metrics_);
                    m->dead_coercion_eliminated_total.fetch_add(dce_stats.eliminated,
                                                                std::memory_order_relaxed);
                }
            }
        }
        workspace_flat_->clear_all_dirty();
        if (compiler_metrics_) {
            auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
            m->typecheck_persistent_cs_cache_hits.store(tc.stats().cs_cache_hits,
                                                        std::memory_order_relaxed);
        }
        return diag.diagnostics().empty();
    } catch (const std::exception&) {
        // [SILENCE-PRIM-#1769] convert throw → fail for fuzzer loops.
        bump_inline_typecheck_exception(compiler_metrics_);
        return false;
    } catch (...) {
        // [SILENCE-PRIM-#1769] unknown throw → fail.
        bump_inline_typecheck_exception(compiler_metrics_);
        return false;
    }
}
namespace {
    // Issue #5877: a mutation only needs the Hard full re-infer when it can move
    // match exhaustiveness (ADT/pattern shape) or when the selective pass already
    // reported diagnostics. A plain body rebind with a SOLVED delta does not.
    bool adt_tag_in_subtree(const aura::ast::FlatAST& flat, aura::ast::NodeId root) {
        if (root == aura::ast::NULL_NODE || root >= flat.size())
            return false;
        std::vector<aura::ast::NodeId> stack{root};
        while (!stack.empty()) {
            const auto id = stack.back();
            stack.pop_back();
            if (id == aura::ast::NULL_NODE || id >= flat.size())
                continue;
            if (flat.has_match_info(id))
                return true;
            const auto tag = flat.get(id).tag;
            if (tag == aura::ast::NodeTag::DefineType)
                return true;
            for (auto c : flat.get(id).children) {
                if (c != aura::ast::NULL_NODE)
                    stack.push_back(c);
            }
        }
        return false;
    }
    bool mutation_touches_adt(const aura::ast::FlatAST& flat,
                              const aura::ast::MutationRecord& rec) {
        return adt_tag_in_subtree(flat, rec.target_node) || adt_tag_in_subtree(flat, rec.parent_id);
    }
    // Issue #5879: per-Evaluator mutate type gate override. Applied around the
    // whole post-mutate typecheck (which runs under the mutation lock) and
    // withdrawn on the way out, so two workspaces in one process can differ.
    // It is written to the THREAD's view (mutate_type_gate::tl_override), not
    // to the process atomics: an earlier version swapped the process value,
    // which re-gated any workspace typechecking concurrently on another thread.
    //
    // Follow-up (#5879 limit): the #2279 production lock and its soft-override
    // opt-out were process-global too, and the per-instance alarm mirror
    // CompilerMetrics::mutate_type_gate_soft_in_production_alarm_total was
    // declared but never bumped. A workspace that states its own lock /
    // soft-override now gets it applied for the duration of its typecheck, and
    // the alarms raised inside are accounted on that workspace's metrics — the
    // process counters stay cumulative for everyone.
    struct MutateGateOverrideScope {
        bool armed = false;
        std::uint8_t prev_mode = 0;
        std::uint8_t prev_locked = 0;
        std::uint8_t prev_soft = 0;
        std::uint64_t alarm_before = 0;
        struct CompilerMetrics* metrics = nullptr;
        MutateGateOverrideScope(std::uint8_t kind, std::uint8_t locked, std::uint8_t soft,
                                struct CompilerMetrics* m) noexcept
            : metrics(m) {
            // Alarms raised during this workspace's typecheck are always
            // accounted here, whether or not this workspace overrides state.
            alarm_before = mutate_type_gate::soft_in_production_alarm_total();
            if (kind == 0 && locked == 0 && soft == 0)
                return;
            auto& tl = mutate_type_gate::tl_override();
            prev_mode = tl.mode;
            prev_locked = tl.locked;
            prev_soft = tl.soft;
            if (kind == 1 || kind == 2)
                tl.mode = kind;
            if (locked == 1 || locked == 2)
                tl.locked = locked;
            if (soft == 1 || soft == 2)
                tl.soft = soft;
            armed = true;
        }
        MutateGateOverrideScope(const MutateGateOverrideScope&) = delete;
        MutateGateOverrideScope& operator=(const MutateGateOverrideScope&) = delete;
        ~MutateGateOverrideScope() {
            const std::uint64_t alarm_now = mutate_type_gate::soft_in_production_alarm_total();
            if (metrics != nullptr && alarm_now > alarm_before) {
                metrics->mutate_type_gate_soft_in_production_alarm_total.fetch_add(
                    alarm_now - alarm_before, std::memory_order_relaxed);
            }
            if (!armed)
                return;
            auto& tl = mutate_type_gate::tl_override();
            tl.mode = prev_mode;
            tl.locked = prev_locked;
            tl.soft = prev_soft;
        }
    };
    // Issue #5877: Hard mode used to latch set_strict(true) on the long-lived
    // checker (never restored). Scope it to the full-recheck block.
    struct StrictScope {
        aura::compiler::TypeChecker& tc;
        bool prev;
        StrictScope(aura::compiler::TypeChecker& t, bool enable)
            : tc(t)
            , prev(t.is_strict()) {
            if (enable)
                tc.set_strict(true);
        }
        ~StrictScope() {
            if (tc.is_strict() != prev)
                tc.set_strict(prev);
        }
    };
} // namespace
bool Evaluator::run_post_mutate_typecheck_no_lock() {
    aura::compiler::phase_stats::Scope phase_typecheck(aura::compiler::phase_stats::Typecheck);
    MutateGateOverrideScope gate_override_scope(
        mutate_type_gate_override(), mutate_gate_production_locked(),
        mutate_gate_soft_override_allowed(),
        static_cast<struct CompilerMetrics*>(compiler_metrics_));
    // Issue #526: post-mutate selective type recheck for Aura
    // mutate primitives (rebind / set-body). When the mutation
    // log has entries, route through infer_flat_partial on the
    // latest record (solve_delta + occurrence re-narrow on the
    // affected subtree only). Fall back to full infer_flat when
    // the log is empty (degenerate / pre-log mutations).
    // Issue #3686: Production/Full unions every MutationRecord
    // written under this Guard (enter checkpoint → end) so a
    // lockless atomic-batch of sibling Defines re-infers all of
    // them, not only log.back(). Soft/Off: keep log.back() only.
    // Issue #1769: never throw into mutate Guard paths.
    try {
        // Issue #2219: every post-mutate typecheck entry (for query/tests).
        mutate_type_gate::g_gate_check_total.fetch_add(1, std::memory_order_relaxed);
        if (compiler_metrics_) {
            auto* gm = static_cast<struct CompilerMetrics*>(compiler_metrics_);
            gm->mutate_type_gate_check_total.fetch_add(1, std::memory_order_relaxed);
            gm->mutate_type_gate_mode.store(mutate_type_gate::is_hard() ? 1 : 0,
                                            std::memory_order_relaxed);
        }
        // Issue #2279: production lock check on every post-mutate TC entry.
        // Bumps soft_in_production_alarm_total when production_locked && Soft;
        // optionally aborts under AURA_HARD_TYPE_GATE_ABORT=1. Idempotent —
        // forensically the alarm counter is a cumulative count of mutates
        // under misconfiguration (more useful than a one-shot boolean).
        mutate_type_gate::check_soft_in_production_or_abort();
        // Issue #4357: a one-line Soft lambda rebind already passed the
        // arity hard gate. ensure_typechecker rebuilds the TypeChecker
        // whenever set_child bumps the flat generation, which was the
        // whole sub-millisecond budget. Skip that rebuild and the
        // selective solver. Hard / production keep the full infer.
        // typecheck-incremental still sees the live workspace.
        {
            const bool hard_gate = mutate_type_gate::is_hard();
            if (rebind_light_path() && !hard_gate &&
                !aura::compiler::typed_audit::production_defaults_active()) {
                note_type_dirty_txn_this_boundary();
                note_infer_solve_solved(true);
                copy_infer_type_export_authority(true);
                // Issue #4362: this skip does not infer. A prior selective
                // refusal left last_mutate_error_ set, and the rebind handler
                // rejects on that string. Drop it so the next closed rebind
                // can commit.
                last_mutate_error_.clear();
                return true;
            }
        }
        if (!workspace_flat_ || !workspace_pool_)
            return true;
        std::optional<aura::compiler::phase_stats::Scope> phase_tc_ensure;
        phase_tc_ensure.emplace(aura::compiler::phase_stats::TcEnsure);
        auto& treg = *static_cast<aura::core::TypeRegistry*>(ensure_type_registry());
        // Issue #2220: long-lived TypeChecker — reuses solve_delta_cs_ / cs_cache_
        // across multi-round Agent mutate (not a cold start each call).
        TypeChecker* tc_ptr = static_cast<TypeChecker*>(ensure_typechecker());
        std::unique_ptr<TypeChecker> stack_tc;
        if (!tc_ptr) {
            stack_tc = std::make_unique<TypeChecker>(treg);
            tc_ptr = stack_tc.get();
            if (compiler_metrics_)
                tc_ptr->set_metrics(compiler_metrics_);
            if (!declared_type_sigs_.empty()) {
                std::unordered_map<std::string, std::string, aura::core::TransparentStringHash,
                                   std::equal_to<>>
                    sig_map;
                std::unordered_map<std::string, std::string, aura::core::TransparentStringHash,
                                   std::equal_to<>>
                    mod_src_map;
                for (auto& [name, decl] : declared_type_sigs_) {
                    sig_map[name] = decl.type_str;
                    if (!decl.module_file.empty())
                        mod_src_map[name] = decl.module_file;
                }
                tc_ptr->inject_type_sigs(sig_map, mod_src_map);
            }
        }
        auto& tc = *tc_ptr;
        // Issue #4397: selective and full post-mutate engines copy this probe.
        tc.set_registered_prim_probe(&prim_name_registered, &primitives_);
        phase_tc_ensure.reset();
        // Issue #4587: runtime already sees host top_env. Seed those names
        // so the post-mutate check does not call a host helper unbound.
        // Truly free names are not in top_env and stay UnboundVariable.
        {
            aura::compiler::phase_stats::Scope phase_tc_host(
                aura::compiler::phase_stats::TcHostNames);
            // Issue #4682 (opt): the seeded set depends only on top_'s
            // binding names. Fingerprint them (no allocation) and skip the
            // rebuild when this checker already holds the same set. A fresh
            // checker has fp 0 and always seeds.
            std::uint64_t host_fp = 0;
            // Issue #5090: collect before the top_ lock. Loading a module
            // binds names and must not run under that shared lock.
            std::vector<std::string> required_names;
            append_workspace_require_names(
                [&](const std::string& path) { return load_module_file(path); }, modules_,
                *workspace_flat_, *workspace_pool_, required_names);
            auto top_bind_guard = top_.lock_bindings_shared(); // #4717 shared top env
            {
                std::uint64_t h = 1469598103934665603ull;
                auto mix = [&](std::uint64_t x) {
                    h ^= x + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
                };
                const auto legacy = top_.bindings();
                mix(legacy.size());
                for (const auto& b : legacy)
                    mix(std::hash<std::string_view>{}(b.first));
                const auto syms = top_.bindings_symid();
                mix(syms.size());
                for (const auto& b : syms)
                    mix(static_cast<std::uint64_t>(b.first));
                // Exports a require/import in THIS workspace source would
                // bind. Fold them into the fingerprint so a new require
                // rebuilds the host set.
                mix(required_names.size());
                for (const auto& n : required_names)
                    mix(std::hash<std::string_view>{}(n));
                host_fp = h | 1ull; // never 0
            }
            if (tc.host_visible_names_fp() == host_fp) {
                // unchanged: keep the checker's current host-visible names
            } else {
                std::vector<std::string> host_names;
                std::unordered_set<std::string> seen;
                auto take = [&](const std::string& nm) {
                    if (nm.empty())
                        return;
                    const char c0 = nm[0];
                    if (c0 == '_' || c0 == '@' || c0 == ':')
                        return;
                    if (seen.insert(nm).second)
                        host_names.push_back(nm);
                };
                for (const auto& binding : top_.bindings())
                    take(binding.first);
                for (const auto& binding : top_.bindings_with_names())
                    take(binding.first);
                for (const auto& n : required_names)
                    take(n);
                tc.set_host_visible_names(std::move(host_names));
                tc.set_host_visible_names_fp(host_fp);
            }
        }
        // Issue #3655: mark infer-ran even when fingerprint is 0 (empty
        // live goals). Distinguishes vacuous SOLVED from skipped SDO.
        auto stage_fp_if_solved = [&]() {
            if (tc.last_delta_solve_status() == SolveResult::SOLVED)
                stage_expected_occurrence_snapshot_fp(aura_occurrence_goal_fingerprint_tc(&tc));
        };
        // Issue #2219: Hard rejects match exhaustiveness diags (Warning or
        // TypeError). Do not force set_strict(true) at construction — apply
        // only on full recheck path below.
        const bool hard_gate = mutate_type_gate::is_hard();
        aura::diag::DiagnosticCollector diag;
        const auto& log = workspace_flat_->all_mutations();
        const bool selective = !log.empty();
        if (selective) {
            tc.set_cache_epoch(defuse_version_.load(std::memory_order_relaxed));
            if (compiler_metrics_)
                tc.set_metrics(compiler_metrics_);
            tc.set_on_narrowing_refresh([this]() { bump_narrowing_refresh_count(); });
            tc.set_on_selective_recheck([this]() { bump_selective_recheck_count(); });
            tc.set_on_touched_roots_snapshot([this](std::size_t n) { set_touched_roots_size(n); });
            tc.set_on_cross_delta_conflict([this]() { bump_cross_delta_conflicts_caught(); });
            // Issue #3228: remirror residual CastOp persist before the
            // dirty txn so under-mark cones still re-typecheck leftover
            // sites. Soft persist empty → 0 extra.
            (void)aura::compiler::dirty::force_residual_castop_undermark_into_cone();
            // Issue #3686: Production/Full union log[enter .. end) into the
            // partial cone. Soft/Off and single-op: extra empty (log.back()).
            std::span<const aura::ast::MutationRecord> extra{};
            if (aura::compiler::typed_audit::production_hard_face_active()) {
                auto& stk = active_mutation_stack();
                if (!stk.empty()) {
                    const auto enter = stk.back().mutation_log_size;
                    if (enter < log.size() && (log.size() - enter) > 1)
                        extra = std::span<const aura::ast::MutationRecord>(log.data() + enter,
                                                                           log.size() - enter);
                }
            }
            // Issue #2516: dirty txn entry (invalidate → re-infer → mirror).
            std::optional<aura::compiler::phase_stats::Scope> phase_tc_infer;
            phase_tc_infer.emplace(aura::compiler::phase_stats::TcInfer);
            const auto reinferred = tc.infer_flat_partial_with_dirty_txn(
                *workspace_flat_, *workspace_pool_, log.back(), diag, nullptr, extra);
            phase_tc_infer.reset();
            (void)reinferred;
            // Issue #3658: this-boundary type cone is now the IR-cascade
            // authority (do not re-run on Guard persist-front / rebind).
            note_type_dirty_txn_this_boundary();
            // Issue #2180/#2220: stash partial CS for composite_txn_commit; with
            // persistent TC the same solve_delta_cs_ is reused next call.
            stash_partial_constraint_state(static_cast<void*>(&tc));
            // Issue #5321: a successful full (non-mutation) boundary is the
            // pre-existing baseline later mutation boundaries are scoped to.
            if (!selective && tc.last_delta_solve_status() == SolveResult::SOLVED &&
                tc.last_type_export_authoritative()) {
                tc.record_baseline_diagnostics(diag.diagnostics(), 0);
            }
            // Issue #3003: Production + not SOLVED → rollback,
            // no stash, no query:type authority (I1/I5).
            // Issue #5321: delta-scoped proof. The boundary collector also
            // holds TypeErrors reported while re-typing caller bodies whose
            // joins are pre-existing. Only an in-scope error (mutation
            // subtree / affected use-site) is this mutation's obligation.
            std::size_t out_of_scope_type_errors = 0;
            // Issue #5878: an out-of-scope TypeError that is NOT in the
            // pre-mutation baseline means the affected cone under-marked a
            // dependent. It must not be silently dropped.
            std::size_t unexplained_out_of_scope = 0;
            bool in_scope_type_error = false;
            if (tc.delta_scope_active()) {
                for (const auto& d : diag.diagnostics()) {
                    if (d.kind != aura::diag::ErrorKind::TypeError)
                        continue;
                    // set-code workspaces report line/col without a file id,
                    // so location.valid() is false; a nonzero position still
                    // attributes the diagnostic.
                    const bool has_pos = d.location.line != 0 || d.location.column != 0;
                    const auto key =
                        has_pos ? TypeChecker::diag_loc_key(d.location.line, d.location.column) : 0;
                    const auto fp = TypeChecker::diag_fingerprint(d);
                    const auto pre_it = pre_mutation_diag_baseline_.find(fp);
                    const bool preexisting =
                        tc.diag_is_baseline(d) ||
                        (pre_it != pre_mutation_diag_baseline_.end() && pre_it->second != 0);
                    if (preexisting || !tc.delta_scope_allows(d.node_id, key)) {
                        ++out_of_scope_type_errors;
                        if (!preexisting) {
                            ++unexplained_out_of_scope;
                            if (compiler_metrics_) {
                                static_cast<struct CompilerMetrics*>(compiler_metrics_)
                                    ->unexplained_out_of_scope_typeerror_total.fetch_add(
                                        1, std::memory_order_relaxed);
                            }
                        }
                    } else {
                        in_scope_type_error = true;
                        if (::std::getenv("AURA_GATE_TRACE") != nullptr)
                            std::fprintf(stderr, "[gate] IN-SCOPE node=%u %u:%u msg=%s\n",
                                         static_cast<unsigned>(d.node_id),
                                         static_cast<unsigned>(d.location.line),
                                         static_cast<unsigned>(d.location.column),
                                         d.message.c_str());
                    }
                }
            } else {
                in_scope_type_error = true; // no scope: historical behaviour
            }
            if (unexplained_out_of_scope > 0 &&
                aura::compiler::typed_audit::production_defaults_active()) {
                // Issue #5878: fail closed. The error is not this mutation's
                // in-scope obligation AND not a pre-mutation fact, so the
                // scope itself is unsound for this mutate.
                last_mutate_error_ = "typecheck after mutate: unexplained out-of-scope TypeError "
                                     "(production fail-closed)";
                note_infer_solve_solved(false);
                return false;
            }
            const bool scoped_clean = tc.delta_scope_active() && !in_scope_type_error &&
                                      unexplained_out_of_scope == 0 &&
                                      tc.last_delta_solve_status() == SolveResult::SOLVED;
            aura::compiler::typed_audit::g_delta_scope_proof_clean.store(scoped_clean);
            if (scoped_clean) {
                // Issue #5321: prune occurrence goals that belong to re-typed
                // caller bodies. The proof fingerprint cap (16) counts the
                // live table, so out-of-scope goals must not ride this commit.
                {
                    auto& goals_cs = tc.constraint_system();
                    std::vector<std::uint32_t> drop_goals;
                    for (const auto& g : goals_cs.occurrence_goals_for_test()) {
                        const auto cid = g.predicate_cond_node;
                        if (cid == 0)
                            continue;
                        std::uint64_t gkey = 0;
                        if (workspace_flat_ && cid < workspace_flat_->size()) {
                            const auto gv = workspace_flat_->get(cid);
                            gkey = TypeChecker::diag_loc_key(gv.line, gv.col);
                        }
                        if (!tc.delta_scope_allows(cid, gkey))
                            drop_goals.push_back(cid);
                    }
                    if (!drop_goals.empty())
                        goals_cs.drop_occurrence_goals_for_conds(drop_goals);
                }
                // Issue #5321: the residual faces and the demoted export
                // authority belong to the unscoped mark set, not to this
                // mutation's scope. Re-grant them so persist can commit.
                aura::compiler::typed_audit::note_pending_full_solve_residual(0, false);
                aura::compiler::typed_audit::clear_occurrence_partial_drift_grant_refuse();
                tc.note_scoped_type_export_authoritative();
            }
            if (::std::getenv("AURA_GATE_TRACE") != nullptr) {
                std::fprintf(stderr, "[gate] scope=%d in_scope=%d out=%zu status=%d clean=%d\n",
                             tc.delta_scope_active() ? 1 : 0, in_scope_type_error ? 1 : 0,
                             out_of_scope_type_errors,
                             static_cast<int>(tc.last_delta_solve_status()), scoped_clean ? 1 : 0);
            }
            if (!tc.last_type_export_authoritative() &&
                aura::compiler::typed_audit::production_defaults_active() && !scoped_clean) {
                commit_cs_live_ = false;
                clear_type_export_authority();
                // Issue #5300: the prefix stays so existing checks still
                // match. A real conflict names the join (or the solver
                // constraint) instead of only saying the delta was not SOLVED.
                std::string msg =
                    "typecheck after mutate: solve_delta not SOLVED (production fail-closed)";
                std::string detail;
                for (const auto& d : diag.diagnostics()) {
                    if (d.kind != aura::diag::ErrorKind::TypeError)
                        continue;
                    const bool names_constraint =
                        d.message.find("incompatible ground types") != std::string::npos ||
                        d.message.find("type constraint") != std::string::npos;
                    if (!detail.empty() && !names_constraint)
                        continue;
                    detail = d.message;
                    if (d.location.valid())
                        detail += " at " + d.location.format();
                    if (names_constraint)
                        break;
                }
                if (!detail.empty()) {
                    msg += ": ";
                    msg += detail;
                }
                last_mutate_error_ = std::move(msg);
                // Issue #3700: Quote-inner TypeError / not-SOLVED must
                // flip last_type_solve_solved so query:type is not green.
                note_infer_solve_solved(false);
                return false;
            }
            // Issue #3004: Production infer SOLVED is in-flight until
            // outermost persist + Full audit (#2938 helper grants).
            // Soft: keep #3003 observe authority after SOLVED infer.
            // Issue #3081: Soft TIMEOUT / CONFLICT copies false — query:type
            // must not read a half-solved cone as authority.
            // Issue #3082: Soft grant is refused while nested/mid is
            // provisional (inflight sticky until outermost persist).
            // Soft no-nested still writes type_export_authoritative_ via
            // copy_infer (#3003 observe / #3081 TIMEOUT copy).
            // Issue #3203: record SOLVED vs TIMEOUT so persist grant cannot
            // override a half-solved face (Production SOLVED still grants).
            // Issue #3237: Production stays inflight until persist + Full
            // residual faces are clear; query:type re-checks at export.
            note_infer_solve_solved(tc.last_delta_solve_status() == SolveResult::SOLVED);
            // Issue #3512: stage expected fp after SOLVED infer so outermost
            // persist is not permanently #3431-unstaged. Fail paths leave 0.
            if (tc.last_delta_solve_status() == SolveResult::SOLVED)
                stage_expected_occurrence_snapshot_fp(aura_occurrence_goal_fingerprint_tc(&tc));
            if (aura::compiler::typed_audit::production_defaults_active())
                note_type_export_inflight();
            else
                copy_infer_type_export_authority(tc.last_type_export_authoritative());
            // Issue #537: mirror per-call TypeChecker narrowing stats
            // into lifetime CompilerMetrics (same as CompilerService
            // typecheck / incremental_infer paths).
            if (compiler_metrics_) {
                auto* m = static_cast<struct CompilerMetrics*>(compiler_metrics_);
                const auto& st = tc.stats();
                m->narrowing_applied_total.fetch_add(st.narrowing_applied,
                                                     std::memory_order_relaxed);
                m->narrowing_skipped_total.fetch_add(st.narrowing_skipped,
                                                     std::memory_order_relaxed);
                m->narrowing_reanalyzed_total.fetch_add(st.narrowing_reanalyzed,
                                                        std::memory_order_relaxed);
                // Issue #340 / #1781 / #1872: predicate_memo_ lifetime totals.
                m->predicate_memo_hits_total.fetch_add(st.predicate_memo_hits,
                                                       std::memory_order_relaxed);
                m->predicate_memo_misses_total.fetch_add(st.predicate_memo_misses,
                                                         std::memory_order_relaxed);
                m->predicate_memo_evictions_total.fetch_add(st.predicate_memo_evictions,
                                                            std::memory_order_relaxed);
                m->predicate_memo_partial_evictions_total.fetch_add(
                    st.predicate_memo_partial_evictions, std::memory_order_relaxed);
                m->and_or_meet_uses_total.fetch_add(st.and_or_meet_uses, std::memory_order_relaxed);
                m->and_or_join_uses_total.fetch_add(st.and_or_join_uses, std::memory_order_relaxed);
                m->narrowing_dirty_recovery_total.fetch_add(st.narrowing_dirty_recovery,
                                                            std::memory_order_relaxed);
                m->typecheck_persistent_cs_cache_hits.store(st.cs_cache_hits,
                                                            std::memory_order_relaxed);
            }
            // Issue #2514: sticky synth hard-fail for boundary authority.
            if (tc.last_linear_synth_hard_fail())
                note_linear_synth_hard_fail_pending();
            // Issue #3044: Production uncovered tag — fail before commit
            // (TypeError also hits mutate_type_gate; this is sticky fail-closed).
            if (tc.last_uncovered_bidirectional_tag_hard_fail() &&
                aura::compiler::typed_audit::production_defaults_active()) {
                last_mutate_error_ =
                    "typecheck after mutate: uncovered bidirectional tag (production fail-closed)";
                return false;
            }
        } else {
            if (compiler_metrics_)
                tc.set_metrics(compiler_metrics_);
            tc.infer_flat(*workspace_flat_, *workspace_pool_, workspace_flat_->root, diag);
            workspace_flat_->clear_all_dirty();
            // Issue #340 / #1781 / #1872: mirror full-infer predicate_memo_
            // into lifetime CompilerMetrics (selective path does this above).
            if (compiler_metrics_) {
                auto* m = static_cast<struct CompilerMetrics*>(compiler_metrics_);
                const auto& st = tc.stats();
                m->predicate_memo_hits_total.fetch_add(st.predicate_memo_hits,
                                                       std::memory_order_relaxed);
                m->predicate_memo_misses_total.fetch_add(st.predicate_memo_misses,
                                                         std::memory_order_relaxed);
                m->predicate_memo_evictions_total.fetch_add(st.predicate_memo_evictions,
                                                            std::memory_order_relaxed);
                m->predicate_memo_partial_evictions_total.fetch_add(
                    st.predicate_memo_partial_evictions, std::memory_order_relaxed);
                m->typecheck_persistent_cs_cache_hits.store(st.cs_cache_hits,
                                                            std::memory_order_relaxed);
            }
            // Issue #2514: sticky synth hard-fail for boundary authority.
            if (tc.last_linear_synth_hard_fail())
                note_linear_synth_hard_fail_pending();
            if (tc.last_uncovered_bidirectional_tag_hard_fail() &&
                aura::compiler::typed_audit::production_defaults_active()) {
                last_mutate_error_ =
                    "typecheck after mutate: uncovered bidirectional tag (production fail-closed)";
                return false;
            }
        }
        {
            auto cm = tc.take_coercions();
            if (!cm.empty()) {
                // Issue #1425: identity elision at CoercionMap apply
                // (AST-level dead-coercion win before IR lowering).
                // Issue #3007: bidirectional check stays on so mutate
                // sites rebuild CoercionMap; Production residual CastOp
                // sweep runs at post-mutate IR DCE (run_coercion_elim).
                if (aura::compiler::typed_audit::production_defaults_active())
                    tc.set_bidirectional_mode(true);
                aura::compiler::DeadCoercionAstStats dce_stats;
                aura::compiler::apply_coercion_map(*workspace_flat_, cm, &dce_stats, &cm);
                // Issue #1615: post-coercion linear revalidation on typed-mutation path.
                if (compiler_metrics_) {
                    auto& treg = *static_cast<aura::core::TypeRegistry*>(ensure_type_registry());
                    (void)aura::compiler::revalidate_linear_after_coercion(
                        *workspace_flat_, *workspace_pool_, treg, cm, nullptr, compiler_metrics_);
                }
                // Issue #659: post-mutate CoercionMap application counts as an
                // incremental coercion win on the typed-mutation path.
                if (compiler_metrics_) {
                    auto* metrics = static_cast<struct CompilerMetrics*>(compiler_metrics_);
                    metrics->coercion_zerooverhead_win_total.fetch_add(dce_stats.applied,
                                                                       std::memory_order_relaxed);
                    if (dce_stats.eliminated > 0) {
                        metrics->dead_coercion_eliminated_total.fetch_add(
                            dce_stats.eliminated, std::memory_order_relaxed);
                    }
                }
            }
        }
        std::vector<aura::diag::Diagnostic> local_diags;
        {
            auto span = diag.diagnostics();
            local_diags.assign(span.begin(), span.end());
        }
        // Selective rebind/set-body recheck can spuriously report UnboundVariable
        // for the rebinding name (partial env does not re-seed the define). Fall
        // back to a full infer_flat before rejecting the mutation — this unblocks
        // mutate:rebind dep-chain p0 cases without masking real full-TC errors.
        // Issue #2219 Hard: always full TC so match exhaustiveness / TypeError
        // are visible (selective path may report empty diags for incomplete match).
        // Issue #5877: a plain body mutation whose selective delta is SOLVED
        // and that touches no ADT/match node does not need the Hard full
        // re-infer — the selective pass already proved the cone. ADT/match
        // shapes and any selective diagnostic keep the historical full walk.
        const bool delta_solved = tc.last_delta_solve_status() == SolveResult::SOLVED;
        const bool adt_touch = !log.empty() && mutation_touches_adt(*workspace_flat_, log.back());
        const bool skip_hard_full =
            selective && hard_gate && local_diags.empty() && delta_solved && !adt_touch;
        if (selective && hard_gate) {
            if (auto* gm = compiler_metrics_
                               ? static_cast<struct CompilerMetrics*>(compiler_metrics_)
                               : nullptr) {
                if (skip_hard_full)
                    gm->post_mutate_full_infer_skipped_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
                else
                    gm->post_mutate_full_infer_after_selective_total.fetch_add(
                        1, std::memory_order_relaxed);
            }
        }
        if (selective && !skip_hard_full && (hard_gate || !local_diags.empty())) {
            // Hard: promote exhaustiveness to TypeError (strict match reporting),
            // restored when this block exits (#5877).
            StrictScope strict_scope(tc, hard_gate);
            aura::diag::DiagnosticCollector full_diag;
            tc.infer_flat(*workspace_flat_, *workspace_pool_, workspace_flat_->root, full_diag);
            workspace_flat_->clear_all_dirty();
            // Issue #2514: full recheck may surface use-after-move synth hard-fail.
            if (tc.last_linear_synth_hard_fail())
                note_linear_synth_hard_fail_pending();
            if (tc.last_uncovered_bidirectional_tag_hard_fail() &&
                aura::compiler::typed_audit::production_defaults_active()) {
                last_mutate_error_ =
                    "typecheck after mutate: uncovered bidirectional tag (production fail-closed)";
                return false;
            }
            {
                auto span = full_diag.diagnostics();
                local_diags.assign(span.begin(), span.end());
            }
            // Issue #2219 Hard: explicit match exhaustiveness walk — selective
            // rebind can leave match sites without TypeError/Warning diags even
            // when a constructor clause was removed.
            if (hard_gate) {
                auto& treg_ex = *static_cast<aura::core::TypeRegistry*>(ensure_type_registry());
                // Issue #3045: under-mark cone-force before the Hard walk.
                // Variant add / arm delete may dirty only a constructor or
                // a single arm; refresh constructors + force containing
                // match sites into dirty_propagation so this walk (and
                // mutate_type_gate Hard) sees the non-exhaustive residual.
                // Issue #3083: complete seed so every match of a mutated
                // ADT type enters the cone (no silent under-seed).
                // Issue #3236: force also marks match arms into the cone.
                // Quiet: no mutation seeds → force is a no-op.
                {
                    std::vector<aura::ast::NodeId> seeds;
                    for (const auto& rec : workspace_flat_->all_mutations()) {
                        if (rec.target_node != 0)
                            seeds.push_back(rec.target_node);
                        if (rec.parent_id != 0)
                            seeds.push_back(rec.parent_id);
                    }
                    (void)force_adt_exhaust_undermark_into_cone(*workspace_flat_, *workspace_pool_,
                                                                treg_ex, seeds, nullptr,
                                                                compiler_metrics_);
                }
                for (aura::ast::NodeId id = 0; id < workspace_flat_->size(); ++id) {
                    if (!workspace_flat_->has_match_info(id))
                        continue;
                    auto exh =
                        check_match_exhaustiveness(*workspace_flat_, *workspace_pool_, treg_ex, id);
                    // Issue #3005: Dynamic-slide is not a proof of exhaustiveness
                    // under Hard / Production (no residual SOLVED via Dynamic).
                    if (exh.via_dynamic) {
                        auto msg = format_match_exhaustiveness_message(exh);
                        if (msg.empty())
                            msg = "match: exhaustiveness unproven (Dynamic subject)";
                        local_diags.push_back(
                            aura::diag::Diagnostic(aura::diag::ErrorKind::TypeError, msg));
                        continue;
                    }
                    if (!exh.checked || exh.exhaustive || exh.missing_constructors.empty())
                        continue;
                    auto msg = format_match_exhaustiveness_message(exh);
                    if (msg.empty())
                        msg = "match: missing constructor";
                    local_diags.push_back(
                        aura::diag::Diagnostic(aura::diag::ErrorKind::TypeError, msg));
                }
            }
            if (local_diags.empty()) {
                last_mutate_error_.clear();
                return true;
            }
            // Issue #CI rebind: full TC can still spuriously report UnboundVariable
            // for top-level Define names when rebind replaces a sugar define
            // `(define (f ...))` with a value form `(define f (lambda ...))` whose
            // body recursively mentions `f`. Collect top-level define names and
            // drop matching UnboundVariable diags (real unbound free vars remain).
            std::unordered_set<std::string> top_defines;
            for (aura::ast::NodeId id = 0; id < workspace_flat_->size(); ++id) {
                auto v = workspace_flat_->get(id);
                if (v.tag == aura::ast::NodeTag::Define && v.sym_id != aura::ast::INVALID_SYM) {
                    auto nm = workspace_pool_->resolve(v.sym_id);
                    if (!nm.empty())
                        top_defines.emplace(nm);
                }
            }
            std::vector<aura::diag::Diagnostic> filtered;
            filtered.reserve(local_diags.size());
            auto* gate_m = compiler_metrics_
                               ? static_cast<struct CompilerMetrics*>(compiler_metrics_)
                               : nullptr;
            mutate_type_gate::g_gate_check_total.fetch_add(1, std::memory_order_relaxed);
            if (gate_m) {
                gate_m->mutate_type_gate_check_total.fetch_add(1, std::memory_order_relaxed);
                gate_m->mutate_type_gate_mode.store(hard_gate ? 1 : 0, std::memory_order_relaxed);
            }
            for (auto& d : local_diags) {
                if (d.kind == aura::diag::ErrorKind::UnboundVariable) {
                    // message is typically the bare variable name (format prefixes kind).
                    if (top_defines.contains(d.message))
                        continue;
                    auto m = d.message;
                    while (!m.empty() && (m.back() == ' ' || m.back() == '\n'))
                        m.pop_back();
                    if (top_defines.contains(m))
                        continue;
                }
                // Issue #2219: match exhaustiveness — Soft skip (legacy), Hard reject.
                const bool match_exh = mutate_type_gate::is_match_exhaustiveness_msg(d.message);
                if (match_exh && (d.kind == aura::diag::ErrorKind::TypeError ||
                                  d.kind == aura::diag::ErrorKind::Warning)) {
                    if (hard_gate) {
                        mutate_type_gate::g_exhaustiveness_reject_total.fetch_add(
                            1, std::memory_order_relaxed);
                        if (gate_m)
                            gate_m->mutate_type_gate_exhaustiveness_reject_total.fetch_add(
                                1, std::memory_order_relaxed);
                        filtered.push_back(std::move(d));
                    } else {
                        mutate_type_gate::g_soft_type_skip_total.fetch_add(
                            1, std::memory_order_relaxed);
                        if (gate_m)
                            gate_m->mutate_soft_type_skip_total.fetch_add(
                                1, std::memory_order_relaxed);
                    }
                    continue;
                }
                // Soft notes/warnings never reject mutations (AC4: Hard keeps this).
                if (d.kind == aura::diag::ErrorKind::Note ||
                    d.kind == aura::diag::ErrorKind::Warning)
                    continue;
                // Issue #5321: an inherited (pre-mutation) TypeError is not
                // this mutation's obligation.
                if (d.kind == aura::diag::ErrorKind::TypeError &&
                    ::std::getenv("AURA_MUTATE_DIAG_SCOPE") != nullptr) {
                    const auto fp_scope = TypeChecker::diag_fingerprint(d);
                    const auto it_scope = pre_mutation_diag_baseline_.find(fp_scope);
                    if (it_scope == pre_mutation_diag_baseline_.end() || it_scope->second == 0) {
                        const bool has_pos = d.location.line != 0 || d.location.column != 0;
                        const auto key =
                            has_pos ? TypeChecker::diag_loc_key(d.location.line, d.location.column)
                                    : 0;
                        if (tc.delta_scope_active() && !tc.delta_scope_allows(d.node_id, key)) {
                            if (::std::getenv("AURA_GATE_TRACE") != nullptr)
                                std::fprintf(stderr, "[gate] out-of-scope msg=%s\n",
                                             d.message.c_str());
                            continue;
                        }
                    }
                    const auto fp = TypeChecker::diag_fingerprint(d);
                    const auto it = pre_mutation_diag_baseline_.find(fp);
                    if (it != pre_mutation_diag_baseline_.end() && it->second != 0) {
                        if (::std::getenv("AURA_GATE_TRACE") != nullptr)
                            std::fprintf(stderr, "[gate] inherited msg=%s\n", d.message.c_str());
                        continue;
                    }
                    if (::std::getenv("AURA_GATE_TRACE") != nullptr)
                        std::fprintf(stderr, "[gate] NEW err node=%u %u:%u msg=%s\n",
                                     static_cast<unsigned>(d.node_id),
                                     static_cast<unsigned>(d.location.line),
                                     static_cast<unsigned>(d.location.column), d.message.c_str());
                }
                filtered.push_back(std::move(d));
            }
            local_diags = std::move(filtered);
            if (local_diags.empty()) {
                last_mutate_error_.clear();
                return true;
            }
            // Soft type noise (Linear refinement, ADT match shape) is tracked by
            // ownership / adt-exhaustiveness metrics; Soft gate does not hard-reject.
            // Keep ParseError / InternalError / ArityMismatch as hard rejects.
            // Issue #CI / p0: UnboundVariable that survived top_defines filtering is a
            // REAL free-var error (e.g. undefined-fn) — must hard-reject so
            // typecheck-status-after-bad-mutate / agents see selective failure.
            // Issue #2219 Hard: any remaining TypeError rejects (only_soft=false).
            bool only_soft = true;
            for (auto& d : local_diags) {
                if (d.kind == aura::diag::ErrorKind::UnboundVariable) {
                    only_soft = false;
                    break;
                }
                if (hard_gate && d.kind == aura::diag::ErrorKind::TypeError) {
                    only_soft = false;
                    mutate_type_gate::g_hard_type_error_reject_total.fetch_add(
                        1, std::memory_order_relaxed);
                    if (gate_m)
                        gate_m->mutate_type_gate_hard_type_error_reject_total.fetch_add(
                            1, std::memory_order_relaxed);
                    break;
                }
                if (hard_gate && mutate_type_gate::is_match_exhaustiveness_msg(d.message)) {
                    only_soft = false;
                    break;
                }
                if (d.kind != aura::diag::ErrorKind::TypeError &&
                    d.kind != aura::diag::ErrorKind::Warning &&
                    d.kind != aura::diag::ErrorKind::Note) {
                    only_soft = false;
                    break;
                }
            }
            if (only_soft) {
                // Soft path: remaining pure TypeError / Warning / Note soft-pass.
                if (!hard_gate) {
                    mutate_type_gate::g_soft_type_skip_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
                    if (gate_m)
                        gate_m->mutate_soft_type_skip_total.fetch_add(1, std::memory_order_relaxed);
                }
                last_mutate_error_.clear();
                stage_fp_if_solved();
                return true;
            }
            // Keep "(selective)" token so typecheck-status fixtures / agents that
            // key off the original selective-failure message still match.
            std::string err = "typecheck after mutate (selective) failed:";
            for (auto& d : local_diags)
                err += " " + d.format() + ";";
            last_mutate_error_ = err;
            // Issue #3700: TypeError reject is not a solved type face.
            note_infer_solve_solved(false);
            return false;
        }
        if (local_diags.empty()) {
            last_mutate_error_.clear();
            stage_fp_if_solved();
            return true;
        }
        std::string err = selective ? "typecheck after mutate (selective) failed:"
                                    : "typecheck after mutate failed:";
        for (auto& d : local_diags)
            err += " " + d.format() + ";";
        last_mutate_error_ = err;
        note_infer_solve_solved(false);
        return false;
    } catch (const std::exception& e) {
        // [SILENCE-PRIM-#1769] convert throw → fail for mutate Guard paths.
        bump_inline_typecheck_exception(compiler_metrics_);
        last_mutate_error_ = std::string("typecheck exception: ") + e.what();
        return false;
    } catch (...) {
        // [SILENCE-PRIM-#1769] unknown throw → fail.
        bump_inline_typecheck_exception(compiler_metrics_);
        last_mutate_error_ = "typecheck exception";
        return false;
    }
}
// Issue #2563: reuse #2560 soft cone default for cross-closure discovery cap.
// Env AURA_PARTIAL_CONE_SOFT when set; else 256. Zero-cost empty dirty path.
static std::size_t partial_cone_soft_cap_for_linear() noexcept {
    const char* e = ::aura::config::raw(::aura::config::Key::AURA_PARTIAL_CONE_SOFT);
    if (e && *e) {
        char* end = nullptr;
        const auto n = std::strtoull(e, &end, 10);
        if (end != e && n > 0 && n <= 1'000'000ull)
            return static_cast<std::size_t>(n);
    }
    return ::aura::scale::kTwoHundredFiftySix;
}
// Issue #2108: hard-block composite commit when linear escapes across
// batch boundaries (live Moved roots + AST escape re-analysis).
// Always runs on composite commit / composite_mode audit — Sampled must
// not skip this path when linear ops are present (see boundary force).
// Returns true if escape was detected (caller must set linear_ok=false).
// Issue #2563: also runs cone-capped cross-closure free-capture discovery.
bool Evaluator::hard_block_cross_batch_linear_escape(
    typed_audit::InvariantAuditResult& r) noexcept {
    const bool has_linear_rt = linear_rt::state_ever_written();
    auto* flat = workspace_flat_;
    auto* pool = workspace_pool_;
    const bool has_linear_ast =
        flat != nullptr && pool != nullptr && flat->size() > 0 && flat->has_linear_ops_live();
    // Issue #6069: when no binding has ever entered a tracked linear state and
    // the workspace AST has zero live Move/Borrow/MutBorrow/Drop nodes, neither
    // the runtime Moved scan nor the AST escape scan can observe an escape.
    // Skipping the 2x 64-shard env_frame_shards_ shared-lock sweeps eliminates
    // the futex contention storm with alloc_env_frame under concurrent serve.
    if (!has_linear_rt && !has_linear_ast)
        return false;
    bool escape = false;
    // 1) Live Moved roots in env frames (runtime ownership half).
    if (has_linear_rt) {
        std::array<std::shared_lock<std::shared_mutex>, kEnvFramesShardCount> env_lock;
        for (std::size_t ef_i = 0; ef_i < kEnvFramesShardCount; ++ef_i)
            env_lock[ef_i] =
                std::shared_lock<std::shared_mutex>(env_frame_shards_[ef_i].mu); // Issue #3900
        for (const auto& fr : env_frames_) {
            for (const auto s : fr.bindings_linear_ownership_state_) {
                if (s == linear_rt::Moved) {
                    escape = true;
                    break;
                }
            }
            if (escape)
                break;
        }
    }
    // 2) AST-level analyze_linear_escape_for_dirty over dirty linear names.
    if (flat && pool && flat->size() > 0 && (has_linear_ast || has_linear_rt)) {
        try {
            std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>
                dirty;
            // Discover Move/Borrow/Drop bindings under every node that looks
            // like a linear ownership op (full-workspace dirty set).
            if (has_linear_ast) {
                using aura::ast::NodeTag;
                for (aura::ast::NodeId id = 0; id < flat->size(); ++id) {
                    const auto tag = flat->tag(id);
                    if (tag == NodeTag::Move || tag == NodeTag::Borrow ||
                        tag == NodeTag::MutBorrow || tag == NodeTag::Drop) {
                        aura::compiler::discover_linear_bindings_in_subtree(*flat, *pool, id,
                                                                            dirty);
                    }
                }
            }
            // Also include names of any env binding already in linear state.
            if (has_linear_rt) {
                std::array<std::shared_lock<std::shared_mutex>, kEnvFramesShardCount> env_lock;
                for (std::size_t ef_i = 0; ef_i < kEnvFramesShardCount; ++ef_i)
                    env_lock[ef_i] = std::shared_lock<std::shared_mutex>(
                        env_frame_shards_[ef_i].mu); // Issue #3900
                for (const auto& fr : env_frames_) {
                    const auto n =
                        std::min(fr.bindings_.size(), fr.bindings_linear_ownership_state_.size());
                    for (std::size_t i = 0; i < n; ++i) {
                        if (fr.bindings_linear_ownership_state_[i] != linear_rt::Untracked &&
                            !fr.bindings_[i].first.empty())
                            dirty.insert(fr.bindings_[i].first);
                    }
                }
            }
            if (!dirty.empty()) {
                std::vector<OwnershipNote> notes;
                LinearEscapeAnalysisResult esc{};
                // Walk from node 0 (workspace forest entry) — covers top-level.
                const aura::ast::NodeId root =
                    flat->size() > 0 ? static_cast<aura::ast::NodeId>(0) : aura::ast::NULL_NODE;
                const bool esc_ok =
                    analyze_linear_escape_for_dirty(*flat, *pool, root, dirty, notes, esc);
                if (!esc_ok || esc.escape_sites > 0)
                    escape = true;
                if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
                    m->linear_escape_reanalysis_total.fetch_add(1, std::memory_order_relaxed);
                    if (esc.escape_while_borrowed)
                        m->linear_escape_while_borrowed_total.fetch_add(esc.escape_while_borrowed,
                                                                        std::memory_order_relaxed);
                    if (esc.escape_after_move)
                        m->linear_escape_after_move_total.fetch_add(esc.escape_after_move,
                                                                    std::memory_order_relaxed);
                }
                // Issue #2563 / #2612 / #2623: cone-capped cross-closure free-capture
                // (Soft depth 1; production_defaults depth 2; env 0..3 hard max 3).
                // Soft: observe only; production/Full/env hard → sticky force
                // (distinct authority; does not re-label as CrossBatchEscape).
                // Depth alone never forces — hard path still linear_cross_closure_hard_enabled().
                // Issue #2623: cone truncation under hard is fail-closed (same
                // CrossClosureEscape / deny=linear-cross-closure-escape).
                CrossClosureEscapeResult cce{};
                const std::size_t cone_cap = partial_cone_soft_cap_for_linear();
                (void)discover_cross_closure_linear_escapes(*flat, *pool, dirty, cone_cap, cce);
                if (cce.cap_truncations)
                    typed_audit::g_typed_mutation_audit_counters
                        .linear_cross_closure_cap_trunc_total.fetch_add(cce.cap_truncations,
                                                                        std::memory_order_relaxed);
                // Issue #2612: depth-2+ nested entry / escape observability.
                if (cce.depth2_entries)
                    typed_audit::g_typed_mutation_audit_counters
                        .linear_cross_closure_depth2_entries_total.fetch_add(
                            cce.depth2_entries, std::memory_order_relaxed);
                if (cce.depth2_escape_sites)
                    typed_audit::g_typed_mutation_audit_counters
                        .linear_cross_closure_depth2_escape_total.fetch_add(
                            cce.depth2_escape_sites, std::memory_order_relaxed);
                const bool hard = typed_audit::linear_cross_closure_hard_enabled();
                bool force_cross_closure = false;
                if (cce.escape_sites > 0) {
                    typed_audit::g_typed_mutation_audit_counters.linear_cross_closure_escape_total
                        .fetch_add(cce.escape_sites, std::memory_order_relaxed);
                    if (hard) {
                        force_cross_closure = true;
                    } else {
                        typed_audit::g_typed_mutation_audit_counters
                            .linear_cross_closure_observe_total.fetch_add(
                                1, std::memory_order_relaxed);
                    }
                }
                // Issue #2623 AC3/AC4: trunc under hard → force; Soft trunc metrics only.
                if (cce.cap_truncations && hard) {
                    force_cross_closure = true;
                    typed_audit::g_typed_mutation_audit_counters
                        .linear_cross_closure_trunc_force_total.fetch_add(
                            1, std::memory_order_relaxed);
                }
                if (force_cross_closure) {
                    typed_audit::g_typed_mutation_audit_counters.linear_cross_closure_force_total
                        .fetch_add(1, std::memory_order_relaxed);
                    r.cross_closure_linear_escape = true;
                    r.linear_ok = false;
                    note_cross_closure_escape_fail();
                }
            }
        } catch (...) {
            // [SILENCE-PRIM] escape analysis failure → treat as escape (safe).
            escape = true;
        }
    }
    if (escape) {
        r.cross_batch_linear_escape = true;
        r.linear_ok = false;
    }
    // Cross-closure hard alone still hard-blocks composite commit (return true)
    // without forcing CrossBatchEscape counter path.
    return escape || r.cross_closure_linear_escape;
}
// Issue #2264: force non-exhaustive ADT result on next invariant audit.
void Evaluator::inject_adt_non_exhaustive_for_test() noexcept {
    inject_adt_non_exhaustive_.store(1, std::memory_order_relaxed);
}
void Evaluator::clear_adt_non_exhaustive_inject_for_test() noexcept {
    inject_adt_non_exhaustive_.store(0, std::memory_order_relaxed);
}
void Evaluator::inject_cross_batch_linear_escape_for_test() noexcept {
    std::unique_lock<std::shared_mutex> lock(env_frame_shards_[0].mu); // Issue #3900
    if (env_frames_.empty()) {
        env_frames_.emplace_back();
        // Issue #4580: keep the published size in sync with direct growth.
        env_frames_published_size_.store(env_frames_.size(), std::memory_order_release);
    }
    auto& fr = env_frames_[0];
    if (fr.bindings_linear_ownership_state_.empty()) {
        fr.bindings_.emplace_back("__escape_test__", make_int(0));
        fr.bindings_linear_ownership_state_.push_back(linear_rt::Moved);
        linear_rt::note_state_written(); // #4683
    } else {
        fr.bindings_linear_ownership_state_[0] = linear_rt::Moved;
        linear_rt::note_state_written(); // #4683
    }
    // Issue #5654: frame 0's snapshot must not keep has_linear == false
    // after this in-place write. The fast path would skip the Moved gate.
    drop_cap_snap_cache(0);
}
// Issue #2105 / #2108: ordered composite / nested / atomic_batch commit barrier.
// Agent-visible type + linear views must not go clean until this sequence
// succeeds: solve_delta_occurrence → linear revalidate → escape hard-block →
// invariant audit → (Full) partial recovery, else reject.
// Issue #2108: cross-batch linear escape never leaves live state (hard-block).
void Evaluator::composite_commit_recheck_exhaustiveness(
    std::uint64_t after_epoch, aura::compiler::typed_audit::CompositeTxnCommitResult& cr) noexcept {
    using namespace aura::compiler::typed_audit;
    // Issue #3236: Production/Full exhaustiveness recheck before
    // TypeLinearCommitProof. Quiet: empty cone + empty ADT goals
    // → two size reads. Soft: observe. Non-exhaustive → reject
    // with reused force_reason solve (1).
    // Issue #3317: outermost success persist
    // (aura_outermost_success_persist_occurrence) runs a sibling
    // complete recheck so concurrent under-seed cannot skip this
    // composite_txn_commit walk.
    ConstraintSystem* cs_ex = nullptr;
    if (commit_type_checker_opaque_)
        cs_ex =
            &static_cast<TypeChecker*>(commit_type_checker_opaque_.load(std::memory_order_acquire))
                 ->constraint_system();
    const bool goals =
        cs_ex && (cs_ex->adt_match_goals_size() != 0 || cs_ex->adt_reverify_roots_size() != 0);
    const bool cone = aura::compiler::dirty::type_ir_union_cone_nonempty();
    if (goals || cone) {
        const bool hard_ex = production_defaults_active() || get_strategy() == AuditStrategy::Full;
        if (!hard_ex) {
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                m->adt_exhaust_soft_observe_total.fetch_add(1, std::memory_order_relaxed);
        } else if (workspace_flat_ && workspace_pool_) {
            auto* treg = static_cast<aura::core::TypeRegistry*>(ensure_type_registry());
            bool exh_fail = false;
            if (treg) {
                for (aura::ast::NodeId id = 0; id < workspace_flat_->size(); ++id) {
                    if (!workspace_flat_->has_match_info(id))
                        continue;
                    auto exh =
                        check_match_exhaustiveness(*workspace_flat_, *workspace_pool_, *treg, id);
                    const bool unproven = exh.via_dynamic || !exh.missing_constructors.empty() ||
                                          (exh.checked && !exh.exhaustive);
                    if (!unproven)
                        continue;
                    exh_fail = true;
                    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
                        m->adt_exhaust_production_reject_total.fetch_add(1,
                                                                         std::memory_order_relaxed);
                        if (exh.via_dynamic)
                            m->adt_exhaust_dynamic_slide_prevented_total.fetch_add(
                                1, std::memory_order_relaxed);
                    }
                    mutate_type_gate::g_exhaustiveness_reject_total.fetch_add(
                        1, std::memory_order_relaxed);
                }
            }
            if (exh_fail) {
                cr.solve_ok = false;
                (void)build_type_linear_commit_proof_from_live_with_outcome(
                    after_epoch, /*would_allow_commit=*/false, /*linear_ok=*/false,
                    kProofLiveGoalCountHintAuto, 0, false,
                    /*force_reason=*/1);
                publish_type_linear_proof_outcome(kTypeLinearProofOutcomeReject);
            }
        }
    }
}
bool Evaluator::composite_commit_required_type_ids(
    bool expected_partial, void* out_commit,
    aura::compiler::typed_audit::CompositeTxnCommitResult& cr) noexcept {
    using namespace aura::compiler::typed_audit;
    auto& c = g_typed_mutation_audit_counters;
    const bool hard_req_autofill = production_defaults_active() ||
                                   get_strategy() == AuditStrategy::Full ||
                                   aura::core::sandbox::is_strict();
    const auto required0 = typed_audit::composite_required_solved_pending();
    if (hard_req_autofill && expected_partial && required0.empty()) {
        std::vector<typed_audit::CompositeRequiredTypeId> filled;
        filled.reserve(typed_audit::kCompositeRequiredTypeAutoFillCap);
        bool more = false;
        auto push_tid = [&](aura::core::TypeId t) {
            if (!t.valid())
                return;
            if (filled.size() >= typed_audit::kCompositeRequiredTypeAutoFillCap) {
                more = true;
                return;
            }
            for (const auto& e : filled) {
                if (e.index == t.index)
                    return;
            }
            filled.push_back({t.index, t.generation});
        };
        auto* commit_tc = commit_type_checker_opaque_
                              ? static_cast<TypeChecker*>(
                                    commit_type_checker_opaque_.load(std::memory_order_acquire))
                              : nullptr;
        if (commit_tc) {
            for (const auto& t : commit_tc->last_occurrence_vars())
                push_tid(t);
            for (const auto& g : commit_tc->constraint_system().occurrence_goals_for_test())
                push_tid(g.var);
            for (const auto idx : commit_tc->constraint_system().touched_roots())
                push_tid(aura::core::TypeId{idx, 0});
        }
        if (commit_occurrence_vars_opaque_) {
            auto* occ =
                static_cast<std::vector<aura::core::TypeId>*>(commit_occurrence_vars_opaque_.get());
            for (const auto& t : *occ)
                push_tid(t);
        }
        if (!filled.empty()) {
            if (typed_audit::composite_required_reject_over_infer()) {
                c.composite_required_type_reject_over_infer_total.fetch_add(
                    1, std::memory_order_relaxed);
                cr.required_type_ok = false;
                cr.required_type_fail_count = static_cast<std::uint32_t>(filled.size());
                cr.solve_ok = false;
                cr.rejected = true;
                cr.committed = false;
                c.composite_required_type_fail_total.fetch_add(1, std::memory_order_relaxed);
                if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                    m->composite_required_type_fail_total.fetch_add(1, std::memory_order_relaxed);
                c.composite_commit_reject_total.fetch_add(1, std::memory_order_relaxed);
                if (out_commit)
                    *static_cast<CompositeTxnCommitResult*>(out_commit) = cr;
                return false;
            }
            typed_audit::set_composite_required_solved(filled);
            c.composite_required_type_auto_fill_total.fetch_add(1, std::memory_order_relaxed);
            if (more)
                c.composite_required_type_auto_fill_capped_total.fetch_add(
                    1, std::memory_order_relaxed);
        }
    }
    return true;
}
void Evaluator::composite_commit_prepare_sdo(
    bool& expected_partial, bool& has_work, bool& auto_partial_from_cone, bool& cone_dirty,
    bool& require_sdo, aura::compiler::typed_audit::CompositeTxnCommitResult& cr) noexcept {
    using namespace aura::compiler::typed_audit;
    auto& c = g_typed_mutation_audit_counters;
    cr.solve_ok = true;
    cr.blame_ok = true;
    const bool agent_expected_partial = txn_dirty();
    has_work = false;
    if (commit_type_checker_opaque_) {
        auto* ctc0 =
            static_cast<TypeChecker*>(commit_type_checker_opaque_.load(std::memory_order_acquire));
        has_work = ctc0->commit_cs_has_work() || commit_cs_live_;
    } else {
        has_work = commit_cs_live_;
    }
    // Issue #2610: type∪IR dirty cone (public helper) — under-marked Agents
    // may leave txn_dirty false while cascade still non-empty.
    // Issue #3228: remirror residual persist first so an empty cone +
    // leftover CastOp cannot grant commit_readiness. Soft persist empty
    // → 0 extra.
    (void)aura::compiler::dirty::force_residual_castop_undermark_into_cone();
    cone_dirty = aura::compiler::dirty::type_ir_union_cone_nonempty();
    const bool under_marked = !agent_expected_partial && (cone_dirty || has_work);
    auto_partial_from_cone = false;
    expected_partial = agent_expected_partial;
    if (under_marked) {
        // Treat as unexpected work (has_work already counted below; cone-only
        // also bumps unexpected so Agents see under-mark signal).
        if (!has_work && cone_dirty) {
            c.composite_commit_unexpected_cs_work_total.fetch_add(1, std::memory_order_relaxed);
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                m->composite_commit_unexpected_cs_work_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
        }
        const bool hard_auto =
            composite_empty_cs_hard_reject_enabled() || production_defaults_active() ||
            get_strategy() == AuditStrategy::Full || aura::core::sandbox::is_strict();
        if (hard_auto) {
            // Force effective expected_partial so empty-CS hard-miss / SDO
            // requirements apply (anti false-green vacuous commit).
            expected_partial = true;
            auto_partial_from_cone = true;
            c.composite_commit_auto_partial_from_cone_total.fetch_add(1, std::memory_order_relaxed);
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                m->composite_commit_auto_partial_from_cone_total.fetch_add(
                    1, std::memory_order_relaxed);
        } else {
            // Soft: observe only — do not change effective expected_partial.
            c.composite_commit_auto_partial_from_cone_observe_total.fetch_add(
                1, std::memory_order_relaxed);
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                m->composite_commit_auto_partial_from_cone_observe_total.fetch_add(
                    1, std::memory_order_relaxed);
        }
        (void)agent_expected_partial;
    }
    // Issue #2851: residual close of #2610. Non-empty mutation log on
    // outermost success boundary forces expected_partial under production
    // or Full strategy (complementary signal to #2610 cone-detect).
    // Quiet path (pending_log_delta == 0): no force, no bump, zero cost.
    // Soft default: zero behavior change. Soft + env opt-in
    // (AURA_COMPOSITE_LOG_FORCES_PARTIAL=1): observe counter bumps only.
    const std::uint64_t pending_log_delta =
        typed_audit::g_composite_commit_log_forces_partial_pending_log_delta.load(
            std::memory_order_relaxed);
    if (pending_log_delta > 0 && !agent_expected_partial) {
        const bool hard_log = production_defaults_active() || get_strategy() == AuditStrategy::Full;
        if (hard_log) {
            // Force effective expected_partial so existing empty-CS hard-miss
            // / SDO matrix (#2345/#2509/#2610) fires — Agent under-mark with
            // non-empty log delta can no longer vacuous-green.
            expected_partial = true;
            c.composite_commit_log_forces_partial_total.fetch_add(1, std::memory_order_relaxed);
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                m->composite_commit_log_forces_partial_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
        } else if (typed_audit::composite_log_forces_partial_env_opt_in()) {
            c.composite_commit_log_forces_partial_observe_total.fetch_add(
                1, std::memory_order_relaxed);
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                m->composite_commit_log_forces_partial_observe_total.fetch_add(
                    1, std::memory_order_relaxed);
        }
    }
    // Matrix cell counters (#2509) — use effective expected after auto.
    if (expected_partial && has_work) {
        c.composite_commit_expected_has_work_total.fetch_add(1, std::memory_order_relaxed);
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
            m->composite_commit_expected_has_work_total.fetch_add(1, std::memory_order_relaxed);
    }
    if (!agent_expected_partial && has_work) {
        // AC4: observe unexpected CS work; under Full/production still solve
        // (never silent drop of dirty CS). Soft Sampled: observe only for the
        // matrix cell (solve still runs when reuse path is available).
        // (Cone-only under_marked already bumped above when !has_work.)
        c.composite_commit_unexpected_cs_work_total.fetch_add(1, std::memory_order_relaxed);
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
            m->composite_commit_unexpected_cs_work_total.fetch_add(1, std::memory_order_relaxed);
    }
    // When has_work, force live-CS path even if commit_cs_live_ lagged.
    // Issue #2610: also force SDO when auto-partial under production and
    // cone dirty (even if CS empty — greenfield SDO then hard-miss).
    require_sdo = has_work || (auto_partial_from_cone && (cone_dirty || expected_partial));
}
bool Evaluator::composite_commit_full_recover(
    std::uint64_t mutation_id, std::uint32_t target_node, std::uint64_t before_epoch,
    std::uint64_t after_epoch, bool nested, bool batch_active, void* out_commit,
    const aura::compiler::typed_audit::InvariantAuditResult& audit,
    aura::compiler::typed_audit::CompositeTxnCommitResult& cr) noexcept {
    using namespace aura::compiler::typed_audit;
    auto& c = g_typed_mutation_audit_counters;
    c.partial_recovery_attempt_total.fetch_add(1, std::memory_order_relaxed);
    c.composite_partial_recover_attempt_total.fetch_add(1, std::memory_order_relaxed);
    if (!audit.linear_ok || audit.cross_batch_linear_escape) {
        c.partial_recovery_linear_total.fetch_add(1, std::memory_order_relaxed);
        c.composite_partial_recover_linear_total.fetch_add(1, std::memory_order_relaxed);
        (void)linear_post_mutate_enforce_all();
        (void)enforce_linear_boundary_consistency(kLinearGcRootAuditTypedMutate,
                                                  /*mark_all_linear=*/true);
    }
    if ((!audit.type_ok || !cr.solve_ok) &&
        !(aura::compiler::typed_audit::production_defaults_active() && !cr.solve_ok)) {
        c.partial_recovery_type_total.fetch_add(1, std::memory_order_relaxed);
        c.composite_partial_recover_type_total.fetch_add(1, std::memory_order_relaxed);
        // Issue #2180: re-run solve_delta_occurrence on stashed CS.
        // Partial type recovery must not paper over CONFLICT/TIMEOUT.
        // Issue #3003: Production + !solve_ok skips recover-commit
        // (fail-closed; no half-solution via Full recover).
        if (commit_type_checker_opaque_ && commit_cs_live_) {
            try {
                auto* ctc = static_cast<TypeChecker*>(
                    commit_type_checker_opaque_.load(std::memory_order_acquire));
                auto& cs = ctc->constraint_system();
                if (mutation_id != 0)
                    cs.set_active_mutation_id(mutation_id);
                std::span<const aura::core::TypeId> occ_span{};
                if (commit_occurrence_vars_opaque_) {
                    auto* occ = static_cast<std::vector<aura::core::TypeId>*>(
                        commit_occurrence_vars_opaque_.get());
                    occ_span = *occ;
                }
                auto sdo2 = aura::compiler::solve_delta_occurrence(cs, occ_span, nullptr,
                                                                   compiler_metrics_);
                using aura::compiler::SolveResult;
                // Issue #2260: reject truncated reverify on recovery re-solve.
                if (sdo2.truncated_reverify)
                    c.boundary_solve_truncated_seen_total.fetch_add(1, std::memory_order_relaxed);
                // Issue #2277 AC1: same production-default escalation on the
                // partial-recovery re-solve path. If escalate returns
                // TIMEOUT, solve_ok remains false (no half-solved ship).
                auto post_escalate2 = cs.escalate_if_production(sdo2.status, nullptr);
                const bool trunc_hard2 =
                    aura::compiler::typed_audit::truncate_commit_hard_enabled();
                cr.solve_ok = (post_escalate2 == SolveResult::SOLVED) &&
                              (!sdo2.truncated_reverify || !trunc_hard2);
                // Issue #2458: re-apply truncate-commit gate on recovery path
                // so Full partial recovery cannot half-green after a soft
                // SOLVED+truncated residual.
                {
                    SolveDeltaOccurrenceResult sdo2_gate = sdo2;
                    sdo2_gate.status = post_escalate2;
                    sdo2_gate.truncated_reverify =
                        sdo2.truncated_reverify || cs.last_reverify_truncated();
                    auto gate2 =
                        aura::compiler::commit_ok_after_delta_snapshot(cs, &sdo2_gate, nullptr);
                    if (gate2.rejected)
                        cr.solve_ok = false;
                    else if (gate2.recovered)
                        cr.solve_ok = true;
                    else if (gate2.observed && post_escalate2 == SolveResult::SOLVED)
                        cr.solve_ok = true;
                }
                // Issue #3031: same drain on Full recovery re-solve.
                {
                    auto drain2 = cs.drain_pending_full_solve_before_commit(nullptr);
                    if (drain2 != SolveResult::SOLVED) {
                        cr.solve_ok = false;
                        const bool hard =
                            production_defaults_active() || get_strategy() == AuditStrategy::Full;
                        if (hard) {
                            (void)build_type_linear_commit_proof_from_live_with_outcome(
                                after_epoch, /*would_allow_commit=*/false,
                                /*linear_ok=*/false, kProofLiveGoalCountHintAuto, 0, false,
                                /*force_reason=*/::aura::scale::kBits16);
                            publish_type_linear_proof_outcome(kTypeLinearProofOutcomeReject);
                        }
                    }
                }
                if (!cr.solve_ok)
                    c.composite_commit_solve_fail_total.fetch_add(1, std::memory_order_relaxed);
            } catch (...) {
                // [SILENCE-PRIM]
                cr.solve_ok = false;
            }
        }
    }
    if (!audit.provenance_ok) {
        c.partial_recovery_provenance_total.fetch_add(1, std::memory_order_relaxed);
        if (workspace_flat_)
            workspace_flat_->restamp_all_node_generations();
        (void)restamp_pinned_stable_refs();
        (void)post_mutation_reflect_validate();
    }
    // Issue #2223: ADT renarrow / revalidate before re-audit.
    if (!audit.adt_ok) {
        c.partial_recovery_adt_total.fetch_add(1, std::memory_order_relaxed);
        partial_recover_adt_exhaustiveness(mutation_id);
    }
    InvariantAuditResult after{};
    const bool after_ok = run_typed_mutation_invariant_audit(
        mutation_id, "composite-txn-partial-recover", target_node, before_epoch, after_epoch,
        /*composite_mode=*/true, &after);
    // Re-run escape hard-block after linear recover (must still be clean).
    InvariantAuditResult esc_after{};
    if (hard_block_cross_batch_linear_escape(esc_after)) {
        after.cross_batch_linear_escape = true;
        after.linear_ok = false;
        c.linear_escape_commit_blocked_total.fetch_add(1, std::memory_order_relaxed);
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
            m->linear_escape_commit_blocked_total.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #2180: require solve_ok after re-solve — type CONFLICT must reject.
    // Issue #2221: incomplete blame under require-on must not ship via recovery
    // (restamp does not synthesize a complete DeltaBlameChain).
    if (!cr.blame_ok)
        after.provenance_ok = false;
    if (after_ok && after.all_ok() && !esc_after.cross_batch_linear_escape && cr.solve_ok &&
        cr.blame_ok) {
        c.partial_recovery_success_total.fetch_add(1, std::memory_order_relaxed);
        c.composite_partial_recover_success_total.fetch_add(1, std::memory_order_relaxed);
        c.composite_commit_ok_total.fetch_add(1, std::memory_order_relaxed);
        record_composite_invariant_audit(nested, batch_active, after);
        clear_txn_dirty();
        cr.audit = after;
        cr.audit_ok = true;
        cr.partial_recovered = true;
        cr.committed = true;
        if (out_commit)
            *static_cast<CompositeTxnCommitResult*>(out_commit) = cr;
        return true;
    }
    c.partial_recovery_fail_total.fetch_add(1, std::memory_order_relaxed);
    cr.audit = after;
    return false;
}
void Evaluator::composite_commit_solve_delta(
    std::uint64_t mutation_id, std::uint64_t after_epoch, bool expected_partial, bool has_work,
    bool& sdo_entered, aura::compiler::typed_audit::CompositeTxnCommitResult& cr) noexcept {
    using namespace aura::compiler::typed_audit;
    auto& c = g_typed_mutation_audit_counters;
    bool sdo_provenance_continuity = true;
    bool sdo_blame_complete = true;
    bool sdo_blame_nonvacuous = false;
    bool partial_cs_hard_empty = false;
    try {
        ConstraintSystem* cs_ptr = nullptr;
        std::span<const aura::core::TypeId> occ_span{};
        std::unique_ptr<TypeChecker> scratch_tc;
        // Issue #2180 / #2509: reuse when opaque TC exists and work is live
        // (or commit_cs_live_ from stash). has_work forces reuse so we never
        // greenfield-empty when the long-lived CS already holds marks.
        const bool reuse = commit_type_checker_opaque_ && (commit_cs_live_ || has_work);
        if (reuse) {
            auto* ctc = static_cast<TypeChecker*>(
                commit_type_checker_opaque_.load(std::memory_order_acquire));
            cs_ptr = &ctc->constraint_system();
            if (commit_occurrence_vars_opaque_) {
                auto* occ = static_cast<std::vector<aura::core::TypeId>*>(
                    commit_occurrence_vars_opaque_.get());
                occ_span = *occ;
            }
            c.composite_commit_solve_reuse_hit_total.fetch_add(1, std::memory_order_relaxed);
            // Issue #2262 / #2345: reuse with empty work is a hard miss when
            // partial was expected (silent SOLVED on empty CS forbidden).
            // Issue #2509 AC2: when has_work, this cell is not empty-miss.
            if (!has_work && expected_partial) {
                partial_cs_hard_empty = true;
                g_partial_cs_hard_empty_miss_total.fetch_add(1, std::memory_order_relaxed);
                c.composite_commit_solve_empty_cs_total.fetch_add(1, std::memory_order_relaxed);
                if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                    m->partial_cs_hard_empty_miss_total.fetch_add(1, std::memory_order_relaxed);
            }
        } else if (type_registry_.load(std::memory_order_relaxed)) {
            // Greenfield only when no partial was stashed (tests / no typecheck).
            auto& reg = *static_cast<aura::core::TypeRegistry*>(
                type_registry_.load(std::memory_order_relaxed));
            scratch_tc = std::make_unique<TypeChecker>(reg);
            if (compiler_metrics_)
                scratch_tc->set_metrics(compiler_metrics_);
            cs_ptr = &scratch_tc->constraint_system();
            c.composite_commit_solve_empty_cs_total.fetch_add(1, std::memory_order_relaxed);
            // Issue #2262 / #2345: expected partial but empty CS → hard miss.
            if (expected_partial) {
                partial_cs_hard_empty = true;
                g_partial_cs_hard_empty_miss_total.fetch_add(1, std::memory_order_relaxed);
                if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                    m->partial_cs_hard_empty_miss_total.fetch_add(1, std::memory_order_relaxed);
            }
        }
        if (cs_ptr) {
            if (mutation_id != 0)
                cs_ptr->set_active_mutation_id(mutation_id);
            std::vector<Constraint> unresolved;
            auto sdo = aura::compiler::solve_delta_occurrence(*cs_ptr, occ_span, &unresolved,
                                                              compiler_metrics_);
            sdo_entered = true;
            c.composite_commit_sdo_entered_total.fetch_add(1, std::memory_order_relaxed);
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                m->composite_commit_sdo_entered_total.fetch_add(1, std::memory_order_relaxed);
            using aura::compiler::SolveResult;
            // Issue #2260: SOLVED alone is insufficient when reverify was
            // truncated — partial type-proof must not commit under hard-gate.
            c.boundary_solve_hard_gate_total.fetch_add(1, std::memory_order_relaxed);
            if (sdo.truncated_reverify) {
                c.boundary_solve_truncated_seen_total.fetch_add(1, std::memory_order_relaxed);
            }
            // Issue #2277 AC1: under production defaults a delta TIMEOUT is
            // escalated to a one-shot full fixpoint (Option A). If still not
            // SOLVED, solve_ok stays false here — never half-solved ship.
            auto post_escalate = cs_ptr->escalate_if_production(sdo.status, &unresolved);
            // Base: SOLVED after optional TIMEOUT escalate.
            // Soft (#2458 AC1): truncated may still commit (observe only).
            // Hard: require !truncated unless gate full-solve recovers.
            const bool trunc_hard = aura::compiler::typed_audit::truncate_commit_hard_enabled();
            cr.solve_ok =
                (post_escalate == SolveResult::SOLVED) && (!sdo.truncated_reverify || !trunc_hard);
            // Issue #2458: anti half-green — truncated reverify or incomplete
            // non-vacuous blame under production/Full/HARD → full solve or reject.
            // Soft Sampled: observe only (AC1); happy path skips full solve (AC4).
            {
                SolveDeltaOccurrenceResult sdo_gate = sdo;
                sdo_gate.status = post_escalate;
                sdo_gate.truncated_reverify =
                    sdo.truncated_reverify || cs_ptr->last_reverify_truncated();
                auto gate =
                    aura::compiler::commit_ok_after_delta_snapshot(*cs_ptr, &sdo_gate, &unresolved);
                if (gate.rejected) {
                    cr.solve_ok = false;
                } else if (gate.recovered) {
                    cr.solve_ok = true;
                    sdo.truncated_reverify = false;
                } else if (gate.observed && post_escalate == SolveResult::SOLVED) {
                    // Soft: allow SOLVED even when truncated (AC1).
                    cr.solve_ok = true;
                }
            }
            composite_commit_recheck_exhaustiveness(after_epoch, cr);
            // Issue #3031: pending_full_solve / locality residual must
            // escalate before TypeLinearCommitProof stamp. Production/Full:
            // drain → SOLVED or hard-reject (force_reason 16). Soft:
            // observe allow. Quiet (empty residual): two size reads.
            {
                auto drain = cs_ptr->drain_pending_full_solve_before_commit(&unresolved);
                if (drain != SolveResult::SOLVED) {
                    cr.solve_ok = false;
                    const bool hard =
                        production_defaults_active() || get_strategy() == AuditStrategy::Full;
                    if (hard) {
                        (void)build_type_linear_commit_proof_from_live_with_outcome(
                            after_epoch, /*would_allow_commit=*/false, /*linear_ok=*/false,
                            kProofLiveGoalCountHintAuto, 0, false,
                            /*force_reason=*/::aura::scale::kBits16);
                        publish_type_linear_proof_outcome(kTypeLinearProofOutcomeReject);
                    }
                }
            }
            // Issue #3512: stage expected fp after SDO+drain SOLVED so
            // outermost persist can pass #3431. Fail leaves 0 (unstaged).
            if (cr.solve_ok)
                stage_expected_occurrence_snapshot_fp(
                    aura_occurrence_goal_fingerprint_tc(commit_type_checker_opaque_));
            // Issue #2262 / #2345: expected-partial + empty CS anti false-green.
            // Production defaults / Full / AURA_COMPOSITE_EMPTY_CS_HARD=1 →
            // hard-reject (solve_ok=false). Dev Sampled soft → observe only
            // (commit may succeed). True vacuous batches (no txn_dirty /
            // expected_partial=false) never set partial_cs_hard_empty.
            // Strict sandbox also hard-rejects (production-like soundness).
            if (partial_cs_hard_empty) {
                const bool hard =
                    composite_empty_cs_hard_reject_enabled() || aura::core::sandbox::is_strict();
                if (hard) {
                    cr.solve_ok = false;
                    c.composite_commit_empty_cs_hard_miss_total.fetch_add(
                        1, std::memory_order_relaxed);
                    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                        m->composite_commit_empty_cs_hard_miss_total.fetch_add(
                            1, std::memory_order_relaxed);
                } else {
                    c.composite_commit_empty_cs_observe_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
                    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                        m->composite_commit_empty_cs_observe_total.fetch_add(
                            1, std::memory_order_relaxed);
                }
            }
            // Issue #2284: compute blame_complete before the publish site
            // so we can capture it on the repair surface.
            const auto& blame = cs_ptr->last_blame_chain();
            const bool blame_complete = blame.is_complete();
            if (!cr.solve_ok) {
                c.composite_commit_solve_fail_total.fetch_add(1, std::memory_order_relaxed);
                c.boundary_solve_force_rollback_total.fetch_add(1, std::memory_order_relaxed);
                // Issue #2284: publish the timeout repair surface so Agents
                // can self-repair without parsing free-form diagnostics.
                // (Captures sdo.unresolved + unresolved_affected_nodes +
                // truncated_reverify + blame_complete.) CompiledMetrics*
                // fetched from this->compiler_metrics_ (member).
                if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
                    m->type_repair_last_timeout_status.store(static_cast<std::uint64_t>(sdo.status),
                                                             std::memory_order_relaxed);
                    m->type_repair_last_unresolved_count.store(sdo.unresolved.size(),
                                                               std::memory_order_relaxed);
                    const std::size_t cap =
                        std::min(sdo.unresolved_affected_nodes.size(),
                                 static_cast<std::size_t>(::aura::scale::kBits16));
                    m->type_repair_last_unresolved_aff_nodes_count.store(cap,
                                                                         std::memory_order_relaxed);
                    for (std::size_t i = 0; i < cap; ++i) {
                        m->type_repair_last_unresolved_aff_nodes[i].store(
                            sdo.unresolved_affected_nodes[i], std::memory_order_relaxed);
                    }
                    m->type_repair_last_truncated_reverify.store(sdo.truncated_reverify ? 1u : 0u,
                                                                 std::memory_order_relaxed);
                    m->type_repair_last_blame_complete.store(blame_complete ? 1u : 0u,
                                                             std::memory_order_relaxed);
                    m->type_repair_publish_total.fetch_add(1, std::memory_order_relaxed);
                    // Issue #2343: re-mirror unresolved graph onto the durable
                    // repair surface at publish time (production escalate /
                    // soft TIMEOUT both land here when !cr.solve_ok).
                    {
                        using aura::compiler::kUnresolvedGraphEdgeQueryCap;
                        using aura::compiler::kUnresolvedGraphSuggestedRootsCap;
                        const std::size_t ec = sdo.unresolved_graph_edges.size();
                        const std::size_t rc = sdo.suggested_roots.size();
                        m->type_repair_unresolved_edge_count.store(ec, std::memory_order_relaxed);
                        m->type_repair_suggested_root_count.store(rc, std::memory_order_relaxed);
                        for (std::size_t i = 0; i < kUnresolvedGraphSuggestedRootsCap; ++i) {
                            m->type_repair_suggested_roots[i].store(
                                i < rc ? sdo.suggested_roots[i] : 0u, std::memory_order_relaxed);
                            // Issue #2548: re-mirror structured reason + degree.
                            const std::uint8_t why = i < sdo.suggested_root_reasons.size()
                                                         ? sdo.suggested_root_reasons[i]
                                                         : 0u;
                            const std::uint32_t deg = i < sdo.suggested_root_degrees.size()
                                                          ? sdo.suggested_root_degrees[i]
                                                          : 0u;
                            m->type_repair_suggested_root_reasons[i].store(
                                why, std::memory_order_relaxed);
                            m->type_repair_suggested_root_degrees[i].store(
                                deg, std::memory_order_relaxed);
                        }
                        m->type_repair_occurrence_replay_miss_count.store(
                            sdo.occurrence_replay_miss_count, std::memory_order_relaxed);
                        m->type_repair_let_poly_suggested_count.store(sdo.let_poly_suggested_count,
                                                                      std::memory_order_relaxed);
                        m->type_repair_occurrence_suggested_count.store(
                            sdo.occurrence_suggested_count, std::memory_order_relaxed);
                        for (std::size_t i = 0; i < kUnresolvedGraphEdgeQueryCap; ++i) {
                            if (i < ec) {
                                const auto& e = sdo.unresolved_graph_edges[i];
                                m->type_repair_edge_var[i].store(e.var_rep,
                                                                 std::memory_order_relaxed);
                                m->type_repair_edge_cix[i].store(e.constraint_index,
                                                                 std::memory_order_relaxed);
                                m->type_repair_edge_kind[i].store(e.kind,
                                                                  std::memory_order_relaxed);
                                m->type_repair_edge_lhs[i].store(e.lhs.index,
                                                                 std::memory_order_relaxed);
                                m->type_repair_edge_rhs[i].store(e.rhs.index,
                                                                 std::memory_order_relaxed);
                            } else {
                                m->type_repair_edge_var[i].store(0, std::memory_order_relaxed);
                                m->type_repair_edge_cix[i].store(0, std::memory_order_relaxed);
                                m->type_repair_edge_kind[i].store(0, std::memory_order_relaxed);
                                m->type_repair_edge_lhs[i].store(0, std::memory_order_relaxed);
                                m->type_repair_edge_rhs[i].store(0, std::memory_order_relaxed);
                            }
                        }
                    }
                }
            }
            // Issue #2221: blame-complete surface after solve_delta_occurrence.
            // Vacuous empty greenfield (no frames, no roots) is exempt so
            // test/no-typecheck commits stay green; non-vacuous incomplete
            // chains are observe-counted and hard-reject under require-on.
            sdo_provenance_continuity = sdo.provenance_continuity;
            sdo_blame_complete = blame_complete;
            sdo_blame_nonvacuous = reuse || !blame.frames.empty() || blame.complete ||
                                   blame.partial || sdo.touched_roots > 0 ||
                                   sdo.occurrence_priority_roots > 0 || sdo.let_poly_roots > 0;
            if (sdo_blame_nonvacuous) {
                c.blame_commit_check_total.fetch_add(1, std::memory_order_relaxed);
                g_blame_commit_check_total.fetch_add(1, std::memory_order_relaxed);
                if (!sdo_blame_complete) {
                    c.blame_commit_incomplete_observe_total.fetch_add(1, std::memory_order_relaxed);
                    g_blame_commit_incomplete_observe_total.fetch_add(1, std::memory_order_relaxed);
                    if (require_blame_complete_on_commit()) {
                        cr.blame_ok = false;
                        c.blame_commit_reject_total.fetch_add(1, std::memory_order_relaxed);
                        g_blame_commit_reject_total.fetch_add(1, std::memory_order_relaxed);
                        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                            m->blame_commit_reject_total.fetch_add(1, std::memory_order_relaxed);
                    }
                } else if (!sdo_provenance_continuity && require_blame_complete_on_commit()) {
                    // Continuity miss with complete-looking chain still fails hard.
                    cr.blame_ok = false;
                    c.blame_commit_reject_total.fetch_add(1, std::memory_order_relaxed);
                    g_blame_commit_reject_total.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        scratch_tc.reset();
    } catch (...) {
        // [SILENCE-PRIM] solve path failure → treat as type fail.
        cr.solve_ok = false;
        c.composite_commit_solve_fail_total.fetch_add(1, std::memory_order_relaxed);
    }
}
bool Evaluator::composite_txn_commit(std::uint64_t mutation_id, std::string_view op_name,
                                     std::uint32_t target_node, std::uint64_t before_epoch,
                                     std::uint64_t after_epoch, bool nested, bool batch_active,
                                     void* out_commit) noexcept {
    using namespace aura::compiler::typed_audit;
    CompositeTxnCommitResult cr{};
    auto& c = g_typed_mutation_audit_counters;
    c.composite_commit_revalidate_total.fetch_add(1, std::memory_order_relaxed);
    // Issue #2545: unified linear force entry before composite audit /
    // partial recovery. Synth sticky early-exits without re-running
    // invariant linear walk (no double-count with linear_invariant_fail).
    if (force_linear_rollback(op_name.empty() ? "composite-linear-force" : op_name)) {
        cr.linear_ok = false;
        cr.audit.linear_ok = false;
        cr.committed = false;
        if (out_commit)
            *static_cast<CompositeTxnCommitResult*>(out_commit) = cr;
        return false;
    }
    // Issue #2644: batch-level TypeVar refined consistency (anti
    // SOLVED-but-drift). When occurrence_goals_ has two live goals for
    // the same var_rep whose refined types fail consistent_unify both
    // directions, the composite is semantically drifted even if the
    // final solve reports SOLVED. AC1 production/Full reject; AC2 Soft
    // observe only. AC4 empty occurrence table → zero cost (helper
    // short-circuits). Folded into composite_txn_commit so #2610
    // empty-CS / auto_partial gates and #2221 commit-barrier are
    // unchanged; this is an additive anti false-green check.
    {
        ConstraintSystem* cs_for_drift = nullptr;
        if (commit_type_checker_opaque_) {
            cs_for_drift = &static_cast<TypeChecker*>(
                                commit_type_checker_opaque_.load(std::memory_order_acquire))
                                ->constraint_system();
        }
        if (cs_for_drift && !cs_for_drift->check_occurrence_refined_consistency()) {
            const bool hard_drift = production_defaults_active() ||
                                    get_strategy() == AuditStrategy::Full ||
                                    aura::core::sandbox::is_strict();
            // Issue #2911: also latch unified refined-consistency face so
            // commit_readiness hard-gates half-green refined schemes even
            // when composite_txn_commit is not the sole gate.
            aura::compiler::typed_audit::note_refined_consistency_drift(hard_drift);
            if (hard_drift) {
                // AC1: production/Full reject commit with type_scheme_drift.
                c.composite_type_scheme_drift_reject_total.fetch_add(1, std::memory_order_relaxed);
                cr.rejected = true;
                cr.committed = false;
                if (out_commit)
                    *static_cast<CompositeTxnCommitResult*>(out_commit) = cr;
                return false;
            }
            // AC2: Soft observe only (allow commit, surface drift metric).
            c.composite_type_scheme_drift_observe_total.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // 1) solve_delta_occurrence (stable constraint surface #2028 / #2180).
    // Prefer stashed post-infer_flat_partial CS + occurrence vars — never
    // rely on a greenfield empty TypeChecker for production composite commit.
    //
    // Issue #2509: symmetric expected_partial ↔ commit_cs_has_work matrix
    // at commit entry (anti false-green / false-empty):
    //   expected|has_work | production hard path
    //   true|false        | hard-miss (#2345)
    //   true|true         | must run SDO; no vacuous SOLVED without SDO
    //   false|false       | structural OK
    //   false|true        | observe + still solve; never silent skip under Full
    //
    // Issue #2610: auto-detect expected_partial from dirty cone / CS work
    // when Agents under-mark. Agent API (txn_dirty) unchanged; effective
    // expected drives hard-miss + force-SDO under production/Full.
    bool expected_partial = false;
    bool has_work = false;
    bool auto_partial_from_cone = false;
    bool cone_dirty = false;
    bool require_sdo = false;
    bool sdo_entered = false;
    composite_commit_prepare_sdo(expected_partial, has_work, auto_partial_from_cone, cone_dirty,
                                 require_sdo, cr);
    if (type_registry_.load(std::memory_order_relaxed) || commit_type_checker_opaque_ ||
        require_sdo)
        composite_commit_solve_delta(mutation_id, after_epoch, expected_partial, has_work,
                                     sdo_entered, cr);
    // Issue #2509 AC2/AC4: has_work (or expected+has_work) must enter SDO.
    // Vacuous SOLVED without solve_delta_occurrence is forbidden — never ship
    // a dirty/live CS as green by skipping the type-proof path. Also covers
    // expected_partial with no type_registry/opaque (no try block at all).
    if (require_sdo && !sdo_entered) {
        cr.solve_ok = false;
        c.composite_commit_solve_fail_total.fetch_add(1, std::memory_order_relaxed);
    }
    if (expected_partial && has_work && !sdo_entered) {
        // AC2: expected + has_work without SDO is hard anti-false-green.
        const bool hard =
            composite_empty_cs_hard_reject_enabled() || aura::core::sandbox::is_strict();
        if (hard) {
            cr.solve_ok = false;
            c.composite_commit_empty_cs_hard_miss_total.fetch_add(1, std::memory_order_relaxed);
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                m->composite_commit_empty_cs_hard_miss_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
        }
    }
    // Issue #2983: production default required TypeId set when Agents
    // under-mark (expected_partial + empty span + non-empty touched).
    // Derive-then-check (cap 16). Soft: skip — empty span stays zero-cost.
    // Explicit non-empty span keeps #2898 semantics. Reject-over-infer
    // (env / test override) hard-rejects with force_reason required_type
    // instead of inferring.
    if (!composite_commit_required_type_ids(expected_partial, out_commit, cr))
        return false;
    // Issue #2898: explicit required TypeId invariant set (anti under-mark
    // false-green). Agents stage TypeIds via set_composite_required_solved
    // that MUST be concrete after SDO (UF binding not a free var). Empty
    // span → zero cost (no walk). Production/Full/Strict: hard reject +
    // composite_required_type_fail_total. Soft: observe-only allow.
    // Does not replace empty-CS / truncate / linear / blame faces.
    // Issue #2983 may have just staged a derived set; this check consumes it.
    {
        const auto required = typed_audit::composite_required_solved_pending();
        if (!required.empty()) {
            c.composite_required_type_checked_total.fetch_add(
                static_cast<std::uint64_t>(required.size()), std::memory_order_relaxed);
            std::uint32_t fail_n = 0;
            ConstraintSystem* cs_req = nullptr;
            void* reg_raw = type_registry_.load(std::memory_order_relaxed);
            aura::core::TypeRegistry* reg_req =
                reg_raw ? static_cast<aura::core::TypeRegistry*>(reg_raw) : nullptr;
            if (commit_type_checker_opaque_) {
                auto* ctc = static_cast<TypeChecker*>(
                    commit_type_checker_opaque_.load(std::memory_order_acquire));
                cs_req = &ctc->constraint_system();
            }
            if (!cs_req || !reg_req) {
                // No live CS / registry: cannot prove any required TypeId concrete.
                fail_n = static_cast<std::uint32_t>(required.size());
            } else {
                for (const auto& rid : required) {
                    const aura::core::TypeId id{rid.index, rid.generation};
                    if (!id.valid()) {
                        ++fail_n;
                        continue;
                    }
                    // find() returns concrete binding when UF root is bound;
                    // free unbound var roots remain is_var → fail.
                    const auto found = cs_req->find(id);
                    if (!found.valid() || reg_req->is_var(found))
                        ++fail_n;
                }
            }
            typed_audit::clear_composite_required_solved(); // consume after check
            cr.required_type_fail_count = fail_n;
            if (fail_n > 0) {
                cr.required_type_ok = false;
                const bool hard_req = production_defaults_active() ||
                                      get_strategy() == AuditStrategy::Full ||
                                      aura::core::sandbox::is_strict();
                if (hard_req) {
                    // AC1 / AC3 production: hard reject (reuse solve face).
                    // Early return mirrors #2644 type_scheme_drift — Full
                    // partial recovery must not re-green an explicit required
                    // TypeId miss (Agent declared invariant).
                    cr.solve_ok = false;
                    cr.rejected = true;
                    cr.committed = false;
                    c.composite_required_type_fail_total.fetch_add(1, std::memory_order_relaxed);
                    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                        m->composite_required_type_fail_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
                    c.composite_commit_reject_total.fetch_add(1, std::memory_order_relaxed);
                    if (out_commit)
                        *static_cast<CompositeTxnCommitResult*>(out_commit) = cr;
                    return false;
                }
                // AC3 Soft: observe only — commit may still succeed.
                c.composite_required_type_observe_total.fetch_add(1, std::memory_order_relaxed);
                if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                    m->composite_required_type_observe_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
            }
        }
    }
    // Issue #4294: #4171 vacuous-empty deny, commit-audit consumer only.
    // Empty frames after txn_dirty / commit_cs_has_work / a live
    // occurrence table are not greenfield. Hard switch is
    // require_blame_complete_on_commit — the same #2221 switch (Full
    // alone stays observe). The unscoped live fill and the proof
    // publisher stay vacuous so the eval license cannot stick false.
    if (cr.blame_ok && require_blame_complete_on_commit() && commit_type_checker_opaque_) {
        auto* ctc_audit =
            static_cast<TypeChecker*>(commit_type_checker_opaque_.load(std::memory_order_acquire));
        const auto& bc_audit = ctc_audit->constraint_system().last_blame_chain();
        const bool occ_nonvacuous = ctc_audit->constraint_system().occurrence_goals_size() > 0;
        const bool mutated = txn_dirty() || ctc_audit->commit_cs_has_work() || occ_nonvacuous;
        if (!commit_audit_blame_ok(bc_audit.is_complete(), bc_audit.frames.empty(), mutated,
                                   /*blame_hard=*/true)) {
            cr.blame_ok = false;
            c.blame_commit_check_total.fetch_add(1, std::memory_order_relaxed);
            g_blame_commit_check_total.fetch_add(1, std::memory_order_relaxed);
            c.blame_commit_incomplete_observe_total.fetch_add(1, std::memory_order_relaxed);
            g_blame_commit_incomplete_observe_total.fetch_add(1, std::memory_order_relaxed);
            c.blame_commit_reject_total.fetch_add(1, std::memory_order_relaxed);
            g_blame_commit_reject_total.fetch_add(1, std::memory_order_relaxed);
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                m->blame_commit_reject_total.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // 2) Linear ownership revalidate (dirty/full sweep + boundary consistency).
    // Issue #2559: type-layer inventory site — three-layer linear wire gate.
    {
        const auto sweep = linear_post_mutate_enforce_all();
        cr.linear_ok = sweep.all_safe || sweep.frames_checked == 0;
        (void)enforce_linear_boundary_consistency(kLinearGcRootAuditTypedMutate,
                                                  /*mark_all_linear=*/false);
        if (!cr.linear_ok)
            c.composite_commit_linear_fail_total.fetch_add(1, std::memory_order_relaxed);
    }
    // 2b) Issue #2108: always hard-block on cross-batch linear escape
    // (independent of Sampled strategy — runs every composite commit).
    InvariantAuditResult escape_probe{};
    if (hard_block_cross_batch_linear_escape(escape_probe)) {
        cr.linear_ok = false;
        c.linear_escape_commit_blocked_total.fetch_add(1, std::memory_order_relaxed);
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
            m->linear_escape_commit_blocked_total.fetch_add(1, std::memory_order_relaxed);
    }
    // 3) Invariant audit (type + linear + provenance) under composite_mode.
    InvariantAuditResult audit{};
    cr.audit_ok =
        run_typed_mutation_invariant_audit(mutation_id, op_name, target_node, before_epoch,
                                           after_epoch, /*composite_mode=*/true, &audit);
    if (!cr.solve_ok)
        audit.type_ok = false;
    if (!cr.linear_ok) {
        audit.linear_ok = false;
    }
    if (escape_probe.cross_batch_linear_escape) {
        audit.cross_batch_linear_escape = true;
        audit.linear_ok = false;
    }
    // Issue #2221: incomplete blame under require-on forces provenance fail
    // so Agents never ship unattributable composite commits.
    if (!cr.blame_ok)
        audit.provenance_ok = false;
    cr.audit = audit;
    record_composite_invariant_audit(nested, batch_active, audit);
    const bool first_ok =
        cr.solve_ok && cr.linear_ok && cr.blame_ok && audit.all_ok() && cr.audit_ok;
    if (first_ok) {
        c.composite_commit_ok_total.fetch_add(1, std::memory_order_relaxed);
        clear_txn_dirty();
        cr.committed = true;
        if (out_commit)
            *static_cast<CompositeTxnCommitResult*>(out_commit) = cr;
        return true;
    }
    // 4) Full strategy: per-category partial recovery then re-audit (#2029).
    // Issue #2108 AC4: partial recovery linear success only if re-audit
    // all_ok (including !cross_batch_linear_escape); otherwise reject.
    if (get_strategy() == AuditStrategy::Full &&
        composite_commit_full_recover(mutation_id, target_node, before_epoch, after_epoch, nested,
                                      batch_active, out_commit, audit, cr))
        return true;
    // Reject: caller performs structural rollback. Never leave escaped
    // linear live (txn_dirty stays set; clear only on success).
    c.composite_commit_reject_total.fetch_add(1, std::memory_order_relaxed);
    if (audit.cross_batch_linear_escape || escape_probe.cross_batch_linear_escape) {
        // Ensure blocked counter is at least 1 for Agent dashboards
        // (may already have been bumped in 2b).
        if (c.linear_escape_commit_blocked_total.load(std::memory_order_relaxed) == 0)
            c.linear_escape_commit_blocked_total.fetch_add(1, std::memory_order_relaxed);
    }
    cr.rejected = true;
    cr.committed = false;
    // Issue #3003: reject clears partial CS stash (no later recover).
    if (!cr.solve_ok) {
        commit_cs_live_ = false;
        clear_type_export_authority();
    }
    if (out_commit)
        *static_cast<CompositeTxnCommitResult*>(out_commit) = cr;
    return false;
}
// Issue #1614 / #2027: TypedMutationAudit real post-mutation invariant suite.
// Type (post_mutation_invariant_check), linear (linear_post_mutate_enforce_all),
// provenance (post_mutation_reflect_validate). Records trail + counters.
// composite_mode: nested / atomic_batch — scan live Moved roots (cross-batch
// linear escape) and stamp composite counters for partial recovery.
bool Evaluator::run_typed_mutation_invariant_audit(std::uint64_t mutation_id,
                                                   std::string_view op_name,
                                                   std::uint32_t target_node,
                                                   std::uint64_t before_epoch,
                                                   std::uint64_t after_epoch, bool composite_mode,
                                                   void* out_result) noexcept {
    typed_audit::InvariantAuditResult r;
    r.composite_mode = composite_mode;
    auto* flat = workspace_flat_;
    auto* pool = workspace_pool_;
    void* reg_raw = type_registry_.load(std::memory_order_relaxed);
    auto* reg = reg_raw ? static_cast<aura::core::TypeRegistry*>(reg_raw) : nullptr;
    // ── Type revalidation (post_mutation_invariant_check) ──
    if (flat && pool && reg) {
        try {
            // Issue #2286: pass cache_epoch to the visitor so the OwnershipEscapeSummary
            // publish key (metrics, cache_epoch) matches what CompilerService uses
            // for the thread-local lookup before lower_to_ir.
            PostMutationInvariantVisitor visitor(*pool, *reg, compiler_metrics(),
                                                 current_cache_epoch());
            const auto& log = std::as_const(*flat).all_mutations();
            const std::size_t start = flat->invariant_checked_prefix();
            for (std::size_t i = start; i < log.size(); ++i) {
                if (log[i].invariant_status == aura::ast::InvariantStatus::NotChecked)
                    visitor.visit_mutation(*flat, log[i]);
            }
            visitor.apply_status_updates(*flat);
            const auto& updated_log = std::as_const(*flat).all_mutations();
            std::size_t next_prefix = start;
            while (next_prefix < updated_log.size()) {
                const auto& rec = updated_log[next_prefix];
                if (rec.invariant_status != aura::ast::InvariantStatus::NotChecked ||
                    (rec.target_node == aura::ast::NULL_NODE &&
                     rec.parent_id == aura::ast::NULL_NODE)) {
                    ++next_prefix;
                } else {
                    break;
                }
            }
            flat->advance_invariant_checked_prefix(next_prefix);
            r.notes_count = static_cast<std::uint32_t>(visitor.notes().size());
            // Ok / NotChecked with zero notes = type_ok; Warnings with notes = fail.
            r.type_ok = visitor.worst_status() != aura::ast::InvariantStatus::Warnings ||
                        visitor.notes().empty();
        } catch (...) {
            // [SILENCE-PRIM-#615] post-mutation type visitor failure →
            // type_ok=false (report field is the failure signal;
            // #1669 class A intentional-return-value).
            r.type_ok = false;
        }
    }
    // No registry/pool: treat as not-applicable (pass).
    // ── Linear ownership (runtime env-frame half of #1538) ──
    {
        const auto sweep = linear_post_mutate_enforce_all();
        r.linear_ok = sweep.all_safe;
        if (sweep.frames_checked == 0)
            r.linear_ok = true; // no frames → N/A pass
    }
    // Issue #2027 / #2108: composite / nested / atomic_batch — no dangling
    // Moved live root and no AST escape may survive a batch commit.
    // hard_block_cross_batch_linear_escape runs Moved scan + AST
    // analyze_linear_escape_for_dirty + #2563 cross-closure discovery
    // (always, not Sampled-gated). Non-composite still needs #2563
    // discovery when workspace is present — hard_block covers both when
    // composite; for non-composite we run discovery-only via the same entry
    // so Agents always get escape/observe counters after mutate.
    if (composite_mode) {
        (void)hard_block_cross_batch_linear_escape(r);
    } else if (workspace_flat_ && workspace_pool_ && workspace_flat_->size() > 0) {
        // Soft/Sampled non-composite: cross-closure observe (or force when hard).
        // Avoid full Moved cross-batch hard-block on non-composite soft paths.
        typed_audit::InvariantAuditResult tmp{};
        (void)hard_block_cross_batch_linear_escape(tmp);
        if (tmp.cross_closure_linear_escape) {
            r.cross_closure_linear_escape = true;
            r.linear_ok = false;
        }
        // Soft observe-only discoveries already bumped counters inside hard_block;
        // do not copy cross_batch_linear_escape onto non-composite Soft paths.
        if (tmp.cross_batch_linear_escape &&
            (typed_audit::production_defaults_active() ||
             typed_audit::get_strategy() == typed_audit::AuditStrategy::Full)) {
            r.cross_batch_linear_escape = true;
            r.linear_ok = false;
        }
    }
    // Issue #2545 / #2563: sticky axes for unified force_linear_rollback
    // classify (pure peek on hard-gate / boundary without re-running walks).
    // Clear on clean so a later force path cannot false-green on stale sticky.
    if (!r.linear_ok)
        note_post_mutate_linear_fail();
    else
        clear_post_mutate_linear_fail();
    if (r.cross_batch_linear_escape)
        note_cross_batch_escape_fail();
    else
        clear_cross_batch_escape_fail();
    if (r.cross_closure_linear_escape)
        note_cross_closure_escape_fail();
    else
        clear_cross_closure_escape_fail();
    // ── Provenance / reflect hygiene (#1611 post_mutation_reflect_validate) ──
    r.provenance_ok = post_mutation_reflect_validate();
    // ── Issue #2223 / #2264: ADT match exhaustiveness in workspace match sites ──
    // Soft post-mutate TC may filter "missing constructor" TypeErrors;
    // the invariant suite still requires exhaustive matches under Full
    // so composite / hard-gate paths cannot ship non-exhaustive ADT self-mod.
    // Soft/Sampled without hard-gate does not force-rollback solely for ADT
    // (finish_mutate_hard_gate / boundary only deny when hard_gate).
    r.adt_ok = true;
    r.adt_match_sites_present = false;
    r.adt_sites_checked = 0;
    r.adt_non_exhaustive = 0;
    // Issue #2264 test seam: inject non-exhaustive before real walk.
    if (inject_adt_non_exhaustive_.exchange(0, std::memory_order_relaxed) != 0) {
        r.adt_ok = false;
        r.adt_match_sites_present = true;
        r.adt_sites_checked = 1;
        r.adt_non_exhaustive = 1;
    } else if (flat && pool && reg && flat->has_match_sites_live()) {
        try {
            const auto n = std::min<std::size_t>(flat->size(), flat->match_info_extent());
            for (aura::ast::NodeId id = 0; id < n; ++id) {
                if (!flat->has_match_info(id))
                    continue;
                r.adt_match_sites_present = true;
                const auto exh = check_match_exhaustiveness(*flat, *pool, *reg, id);
                if (!exh.checked && !exh.via_dynamic)
                    continue;
                ++r.adt_sites_checked;
                // Issue #3005: via_dynamic is not exhaustive (Production /
                // Full must not keep a stale Dynamic proof).
                if (!exh.exhaustive || exh.via_dynamic) {
                    ++r.adt_non_exhaustive;
                    r.adt_ok = false;
                }
            }
        } catch (...) {
            // [SILENCE-PRIM] ADT walk failure → adt_ok=false (fail-closed).
            r.adt_ok = false;
        }
    }
    // Issue #3358: sticky adt_ok=false for unified force_linear_rollback
    // under production/Full. Soft still observes via
    // adt_non_exhaustive_sites_total (classify returns None).
    if (!r.adt_ok)
        note_adt_non_exhaustive_fail();
    else
        clear_adt_non_exhaustive_fail();
    const auto fid = static_cast<std::int64_t>(aura_fiber_current_id());
    typed_audit::record_invariant_audit_result(mutation_id, op_name, r, before_epoch, after_epoch,
                                               target_node, fid, capability_tenant_id());
    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics())) {
        m->typed_mutation_invariant_audits_total.fetch_add(1, std::memory_order_relaxed);
        // #1894 AC aliases on CompilerMetrics
        m->typed_mutation_audit_triggered_total.fetch_add(1, std::memory_order_relaxed);
        if (!r.all_ok()) {
            m->typed_mutation_invariant_violations_total.fetch_add(1, std::memory_order_relaxed);
            m->typed_mutation_violations_caught_total.fetch_add(1, std::memory_order_relaxed);
            m->provenance_blame_chain_hits_total.fetch_add(1, std::memory_order_relaxed);
        }
        if (r.type_ok)
            m->typed_mutation_type_ok_total.fetch_add(1, std::memory_order_relaxed);
        if (r.linear_ok)
            m->typed_mutation_linear_ok_total.fetch_add(1, std::memory_order_relaxed);
        if (r.provenance_ok)
            m->typed_mutation_prov_ok_total.fetch_add(1, std::memory_order_relaxed);
        if (r.adt_ok)
            m->typed_mutation_adt_ok_total.fetch_add(1, std::memory_order_relaxed);
        else
            m->typed_mutation_adt_fail_total.fetch_add(1, std::memory_order_relaxed);
        // Issue #1924: mirror TypedMutationAudit blame completeness into
        // CompilerMetrics (AI multi-round self-modify audit surface).
        if (mutation_id != 0) {
            if (r.all_ok())
                m->blame_chain_complete_total.fetch_add(1, std::memory_order_relaxed);
            else
                m->blame_propagation_miss_total.fetch_add(1, std::memory_order_relaxed);
        }
        m->blame_propagation_wired.store(1, std::memory_order_relaxed);
        // Issue #1884: mirror process-wide correlation into CompilerMetrics.
        const auto& ac = typed_audit::g_typed_mutation_audit_counters;
        m->type_propagation_invariant_correlation_total.store(
            ac.type_prop_invariant_correlation_total.load(std::memory_order_relaxed),
            std::memory_order_relaxed);
        m->type_propagation_invariant_pass_with_evidence_total.store(
            ac.type_prop_invariant_pass_with_evidence_total.load(std::memory_order_relaxed),
            std::memory_order_relaxed);
        m->type_propagation_invariant_fail_with_evidence_total.store(
            ac.type_prop_invariant_fail_with_evidence_total.load(std::memory_order_relaxed),
            std::memory_order_relaxed);
        m->type_propagation_evidence_lost_total.store(
            ac.type_prop_evidence_lost_total.load(std::memory_order_relaxed),
            std::memory_order_relaxed);
        m->predicate_memo_evict_invariant_correlation_total.store(
            ac.predicate_memo_evict_correlated_total.load(std::memory_order_relaxed),
            std::memory_order_relaxed);
    }
    if (out_result)
        *static_cast<typed_audit::InvariantAuditResult*>(out_result) = r;
    return r.all_ok();
}
namespace {
    // Issue #2260: inject stamps a same-TU face so the hard-gate cannot
    // silent-green when solve_delta recovers the CS markers.
    thread_local bool g_commit_cs_truncated_inject_pending = false;
} // namespace
// ── Issue #2260: MutationBoundary type-proof (SOLVED / !truncated) ───────
//
// Extends composite commit's SOLVED requirement (#2180) to every hard-gate
// boundary exit. Soft/Sampled small dirty may continue with truncated_seen
// metrics only — never leave Full/Strict with partial type-proof live.
bool Evaluator::boundary_solve_proof_gate(bool hard_gate, bool linear_ops_present,
                                          std::uint64_t nodes_changed, bool* out_truncated,
                                          bool* out_force_fail) noexcept {
    using namespace aura::compiler::typed_audit;
    using aura::compiler::SolveResult;
    auto& ac = g_typed_mutation_audit_counters;
    if (out_truncated)
        *out_truncated = false;
    if (out_force_fail)
        *out_force_fail = false;
    if (hard_gate)
        ac.boundary_solve_hard_gate_total.fetch_add(1, std::memory_order_relaxed);
    const bool inject_trunc = g_commit_cs_truncated_inject_pending;
    if (inject_trunc) {
        g_commit_cs_truncated_inject_pending = false;
        ac.boundary_solve_truncated_seen_total.fetch_add(1, std::memory_order_relaxed);
        if (out_truncated)
            *out_truncated = true;
    }
    // No type system / no workspace → proof N/A (treat as ok),
    // except an inject truncated face under hard-gate must still
    // force-fail (never silent continue).
    if (!workspace_flat_ || !type_registry_.load(std::memory_order_relaxed)) {
        if (inject_trunc && hard_gate) {
            ac.boundary_solve_force_rollback_total.fetch_add(1, std::memory_order_relaxed);
            if (out_force_fail)
                *out_force_fail = true;
            return false;
        }
        return true;
    }
    auto run_sdo =
        [&](ConstraintSystem& cs,
            std::span<const aura::core::TypeId> occ) -> aura::compiler::SolveDeltaOccurrenceResult {
        try {
            return aura::compiler::solve_delta_occurrence(cs, occ, nullptr, compiler_metrics_);
        } catch (...) {
            // [SILENCE-PRIM] solve failure → TIMEOUT-shaped fail.
            aura::compiler::SolveDeltaOccurrenceResult bad{};
            bad.status = SolveResult::TIMEOUT;
            bad.truncated_reverify = true;
            return bad;
        }
    };
    ConstraintSystem* cs_ptr = nullptr;
    std::span<const aura::core::TypeId> occ_span{};
    if (commit_type_checker_opaque_ && commit_cs_live_) {
        auto* ctc =
            static_cast<TypeChecker*>(commit_type_checker_opaque_.load(std::memory_order_acquire));
        cs_ptr = &ctc->constraint_system();
        if (commit_occurrence_vars_opaque_) {
            auto* occ =
                static_cast<std::vector<aura::core::TypeId>*>(commit_occurrence_vars_opaque_.get());
            occ_span = *occ;
        }
    }
    bool solved = true;
    bool truncated = false;
    bool has_unresolved_nodes = false;
    if (inject_trunc)
        truncated = true;
    if (cs_ptr) {
        if (!truncated && cs_ptr->last_reverify_truncated()) {
            truncated = true;
            ac.boundary_solve_truncated_seen_total.fetch_add(1, std::memory_order_relaxed);
            if (out_truncated)
                *out_truncated = true;
        }
        auto sdo = run_sdo(*cs_ptr, occ_span);
        solved = (sdo.status == SolveResult::SOLVED);
        has_unresolved_nodes = !sdo.unresolved_affected_nodes.empty() || !sdo.unresolved.empty();
        if (sdo.truncated_reverify) {
            if (!truncated)
                ac.boundary_solve_truncated_seen_total.fetch_add(1, std::memory_order_relaxed);
            truncated = true;
            if (out_truncated)
                *out_truncated = true;
        }
        // Issue #2458: Soft observe / Hard full-solve-or-reject on truncated
        // or incomplete blame (residual half-green after #2260 soft continue).
        {
            SolveDeltaOccurrenceResult sdo_gate{};
            sdo_gate.status = sdo.status;
            sdo_gate.truncated_reverify = truncated;
            sdo_gate.unresolved = sdo.unresolved;
            auto gate = aura::compiler::commit_ok_after_delta_snapshot(*cs_ptr, &sdo_gate, nullptr);
            if (gate.observed && !hard_gate)
                return true; // Soft AC1
            if (gate.recovered) {
                if (out_truncated)
                    *out_truncated = false;
                return true; // Hard recovered via full solve
            }
            if (gate.rejected) {
                // Fall through to hard-gate force-fail / soft still continues below.
                if (!hard_gate)
                    return true; // Soft never force-fails here
                solved = false;
                truncated = true;
                if (out_truncated)
                    *out_truncated = true;
            } else if (!hard_gate) {
                // Happy path soft: continue.
                return true;
            } else if (solved && !truncated && gate.allow) {
                return true; // AC4 hard happy path
            }
        }
        // Soft/Sampled without CS-side bad snap already returned above.
        if (!hard_gate)
            return true;
        if (solved && !truncated)
            return true;
        // AC4: TIMEOUT / partial should expose affected nodes when hard-gate fires.
        (void)has_unresolved_nodes;
    } else {
        // No stashed CS: soft continues; hard-gate will full-resync below.
        if (!hard_gate)
            return true;
        solved = false;
        truncated = false;
    }
    // Hard-gate: prefer full resync when type-only / cheap dirty; else force-fail.
    const auto force_n =
        production_defaults_active() ? kAuditForceNodesChangedProduction : kAuditForceNodesChanged;
    const bool prefer_rollback = linear_ops_present || nodes_changed >= force_n;
    if (!prefer_rollback) {
        ac.boundary_solve_full_resync_total.fetch_add(1, std::memory_order_relaxed);
        // Full re-infer (selective empty log → full path inside helper).
        const bool resync_ok = run_post_mutate_typecheck_no_lock();
        // Re-solve on stashed CS after resync when available.
        if (commit_type_checker_opaque_ && commit_cs_live_) {
            auto* ctc = static_cast<TypeChecker*>(
                commit_type_checker_opaque_.load(std::memory_order_acquire));
            auto& cs2 = ctc->constraint_system();
            std::span<const aura::core::TypeId> occ2{};
            if (commit_occurrence_vars_opaque_) {
                auto* occ = static_cast<std::vector<aura::core::TypeId>*>(
                    commit_occurrence_vars_opaque_.get());
                occ2 = *occ;
            }
            auto sdo2 = run_sdo(cs2, occ2);
            if (sdo2.truncated_reverify) {
                ac.boundary_solve_truncated_seen_total.fetch_add(1, std::memory_order_relaxed);
                if (out_truncated)
                    *out_truncated = true;
            }
            if (sdo2.status == SolveResult::SOLVED && !sdo2.truncated_reverify)
                return true;
            // Full resync cleared diags but reverify still truncated → still fail hard.
            if (resync_ok && sdo2.status == SolveResult::SOLVED && !sdo2.truncated_reverify)
                return true;
            (void)resync_ok;
        } else if (resync_ok) {
            // No CS after resync: empty-diag full infer is the proof.
            return true;
        }
    }
    // Force-fail path (AC1: never silent continue under hard-gate).
    ac.boundary_solve_force_rollback_total.fetch_add(1, std::memory_order_relaxed);
    if (out_force_fail)
        *out_force_fail = true;
    return false;
}
// ── Issue #2514 / #2545: unified linear hard-fail ↔ MutationBoundary ──
//
// Exit decision table (single source of truth for Agents) — Issue #2545:
//   | synth hard-fail (prod/strict) | Soft Warning only | synth clean      |
//   | force rollback; skip soft     | no force from     | post-mutate      |
//   | partial recovery; deny kind   | synth flag; audit | ownership+escape |
//   | = linear-synth-hard-fail;     | may still run     | defense-in-depth |
//   | no Success audit for mid;     |                   | (#2263/#2108)    |
//   | NO linear_invariant_fail      |                   |                  |
//   | re-bump for same mid          |                   |                  |
//   |-------------------------------|-------------------|------------------|
//   | PostMutateLinear (#1614)      | CrossBatchEscape  | None (all clean) |
//   | force under hard-gate/Full    | (#2108) force;    | zero extra force |
//   | linear_invariant_fail via     | escape counters   | counters         |
//   | audit walk only               | via hard_block    |                  |
//
// Counter ownership (no double-count of same logical violation):
//   linear_synth_violation_total / linear_synth_hard_fail_total — synthesize
//   linear_invariant_fail — post-mutate invariant linear walk only
//   linear_synth_boundary_force_rollback_total — synth early-exit path only
//   hard_gate_force_rollback_total — all force_linear_rollback authorities
//
// All hard-gate / outermost boundary exit / composite reject call sites
// must use force_linear_rollback (Issue #2545 AC6). deny_if_linear_synth
// is a thin back-compat alias.
bool Evaluator::linear_synth_hard_fail_pending() const noexcept {
    if (linear_synth_hard_fail_pending_.load(std::memory_order_relaxed) != 0)
        return true;
    if (persistent_typechecker_opaque_) {
        auto* tc = static_cast<const TypeChecker*>(persistent_typechecker_opaque_.get());
        if (tc->last_linear_synth_hard_fail())
            return true;
    }
    if (commit_type_checker_opaque_ &&
        commit_type_checker_opaque_ != persistent_typechecker_opaque_.get()) {
        auto* tc = static_cast<const TypeChecker*>(
            commit_type_checker_opaque_.load(std::memory_order_acquire));
        if (tc->last_linear_synth_hard_fail())
            return true;
    }
    if (guard_infer_engine_opaque_) {
        auto* eng = static_cast<const InferenceEngine*>(guard_infer_engine_opaque_.get());
        if (eng->linear_synth_hard_fail())
            return true;
    }
    return false;
}
void Evaluator::note_linear_synth_hard_fail_pending() noexcept {
    linear_synth_hard_fail_pending_.store(1, std::memory_order_relaxed);
}
void Evaluator::clear_linear_synth_hard_fail_pending() noexcept {
    std::scoped_lock state_lock(typecheck_state_mtx_);
    linear_synth_hard_fail_pending_.store(0, std::memory_order_relaxed);
    if (persistent_typechecker_opaque_) {
        static_cast<TypeChecker*>(persistent_typechecker_opaque_.get())
            ->clear_last_linear_synth_hard_fail();
    }
    if (commit_type_checker_opaque_ &&
        commit_type_checker_opaque_ != persistent_typechecker_opaque_.get()) {
        static_cast<TypeChecker*>(commit_type_checker_opaque_.load(std::memory_order_acquire))
            ->clear_last_linear_synth_hard_fail();
    }
    if (guard_infer_engine_opaque_) {
        static_cast<InferenceEngine*>(guard_infer_engine_opaque_.get())
            ->clear_linear_synth_hard_fail();
    }
}
bool Evaluator::last_post_mutate_linear_fail() const noexcept {
    return last_post_mutate_linear_fail_.load(std::memory_order_relaxed) != 0;
}
void Evaluator::note_post_mutate_linear_fail() noexcept {
    last_post_mutate_linear_fail_.store(1, std::memory_order_relaxed);
}
void Evaluator::clear_post_mutate_linear_fail() noexcept {
    last_post_mutate_linear_fail_.store(0, std::memory_order_relaxed);
}
bool Evaluator::last_cross_batch_escape_fail() const noexcept {
    return last_cross_batch_escape_fail_.load(std::memory_order_relaxed) != 0;
}
void Evaluator::note_cross_batch_escape_fail() noexcept {
    last_cross_batch_escape_fail_.store(1, std::memory_order_relaxed);
}
void Evaluator::clear_cross_batch_escape_fail() noexcept {
    last_cross_batch_escape_fail_.store(0, std::memory_order_relaxed);
}
bool Evaluator::last_cross_closure_escape_fail() const noexcept {
    return last_cross_closure_escape_fail_.load(std::memory_order_relaxed) != 0;
}
void Evaluator::note_cross_closure_escape_fail() noexcept {
    last_cross_closure_escape_fail_.store(1, std::memory_order_relaxed);
}
void Evaluator::clear_cross_closure_escape_fail() noexcept {
    last_cross_closure_escape_fail_.store(0, std::memory_order_relaxed);
}
bool Evaluator::last_adt_non_exhaustive_fail() const noexcept {
    return last_adt_non_exhaustive_fail_.load(std::memory_order_relaxed) != 0;
}
void Evaluator::note_adt_non_exhaustive_fail() noexcept {
    last_adt_non_exhaustive_fail_.store(1, std::memory_order_relaxed);
}
void Evaluator::clear_adt_non_exhaustive_fail() noexcept {
    last_adt_non_exhaustive_fail_.store(0, std::memory_order_relaxed);
}
// Issue #2642: clear pending flag for LinearDensifyRootMismatch authority.
// Forward-compatible stub — full O(dirty) walk + flag-set site is the
// follow-up commit; for now this just makes the symbol resolve so the
// force_linear_rollback switch compiles. Idempotent no-op.
void Evaluator::clear_linear_densify_root_mismatch_pending() noexcept {
    // No pending flag yet — scan_linear_roots_after_densify returns
    // false under current scaffold (early-return / observe-only).
}
Evaluator::LinearForceAuthority
Evaluator::classify_linear_force(const void* precomputed_invariant_result) const noexcept {
    // Synth sticky wins (highest authority — TypeError already published).
    // Soft Warning never sets the sticky flag (#2514 / #2357).
    if (linear_synth_hard_fail_pending())
        return LinearForceAuthority::SynthHardFail;
    const bool linear_hard = typed_audit::production_defaults_active() ||
                             typed_audit::get_strategy() == typed_audit::AuditStrategy::Full ||
                             aura::core::sandbox::is_strict();
    const bool adt_hard = typed_audit::production_defaults_active() ||
                          typed_audit::get_strategy() == typed_audit::AuditStrategy::Full;
    // Optional precomputed audit result (avoids re-running linear walk).
    if (precomputed_invariant_result) {
        const auto* r =
            static_cast<const typed_audit::InvariantAuditResult*>(precomputed_invariant_result);
        // Soft/Sampled: discovery already bumped observe counters. Forcing
        // here undoes an admitted mutate:rebind (#t + old body) on the
        // success-path exit_mutation_boundary walk.
        if (linear_hard && r->cross_closure_linear_escape)
            return LinearForceAuthority::CrossClosureEscape;
        if (linear_hard && r->cross_batch_linear_escape)
            return LinearForceAuthority::CrossBatchEscape;
        if (linear_hard && !r->linear_ok)
            return LinearForceAuthority::PostMutateLinear;
        // Issue #3358: production/Full adt_ok=false uses the unified force
        // entry. Soft classify stays None (observe-only).
        if (!r->adt_ok && adt_hard)
            return LinearForceAuthority::AdtNonExhaustive;
    }
    // Sticky post-mutate / escape axes (set by audit; pure peek).
    if (linear_hard && last_cross_closure_escape_fail())
        return LinearForceAuthority::CrossClosureEscape;
    if (linear_hard && last_cross_batch_escape_fail())
        return LinearForceAuthority::CrossBatchEscape;
    if (linear_hard && last_post_mutate_linear_fail())
        return LinearForceAuthority::PostMutateLinear;
    if (adt_hard && last_adt_non_exhaustive_fail())
        return LinearForceAuthority::AdtNonExhaustive;
    return LinearForceAuthority::None;
}
// Issue #2642: Phase 5 O(dirty) live linear-root consistency scan.
// Walks the dirty cone (or live pin set) and re-sims OwnershipEnv
// against the post-compact addresses; returns true on mismatch (caller
// routes to LinearDensifyRootMismatch force-rollback under prod/Full,
// or bumps the observe counter under Soft).
// Empty dirty / no linear ops → zero cost (early-return).
// Bounds the walk strictly (dirty cone or live pin set size); never
// full-heap.
//
// Issue #2673: hard-path lock — under production/Full, scan is the
// fail-closed invariant on densify → linear-root consistency. Detects
// mismatches via the test seam inject_linear_densify_scan_mismatch_for_test
// (CAS-consumed per call). Under Soft, scan consumes the inject AND
// bumps the observe counter (no force-rollback). linear_ops_present
// short-circuits zero cost on both paths (AC3).
bool Evaluator::scan_linear_roots_after_densify(bool linear_ops_present) noexcept {
    using namespace aura::compiler::typed_audit;
    auto& ac = g_typed_mutation_audit_counters;
    // AC3: zero-cost short-circuit when no linear ops / empty dirty pin set
    if (!linear_ops_present) {
        return false; // counters unchanged — truly zero cost
    }
    // AC1/AC2: consume one pending injected mismatch per call (Issue #2673
    // test seam; #2642 walk consumes in the follow-up commit). The CAS
    // loop is the same shape as the test inject pattern in
    // envframe_lifetime.ixx (atomic bump + drain).
    auto pending = ac.linear_densify_scan_mismatch_inject_pending.load(std::memory_order_relaxed);
    while (pending > 0 &&
           !ac.linear_densify_scan_mismatch_inject_pending.compare_exchange_weak(
               pending, pending - 1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
        // retry with reloaded value
    }
    const bool mismatch_detected = pending > 0;
    const bool under_prod = production_defaults_active();
    if (!under_prod) {
        // AC2: Soft path bumps observe counter only (no force-rollback).
        ac.linear_densify_scan_mismatch_observe_total.fetch_add(1, std::memory_order_relaxed);
        return false; // Soft never forces, even with inject present
    }
    // AC1: production/Full path returns true on mismatch — caller routes
    // to force_linear_rollback(LinearDensifyRootMismatch) which bumps
    // linear_densify_scan_mismatch_total and sets deny_kind.
    return mismatch_detected;
}
bool Evaluator::force_linear_rollback(std::string_view op,
                                      const void* precomputed_invariant_result) noexcept {
    using namespace aura::compiler::typed_audit;
    auto auth = classify_linear_force(precomputed_invariant_result);
    // Issue #2673: op-string fallback for LinearDensifyRootMismatch.
    // classify_linear_force returns None when precomputed_invariant_result
    // is null and no sticky post-mutate / escape axis is set, but the
    // #2673 production path (evaluator_mutation_boundary.cpp Phase 5
    // driver) routes densify-root mismatch via op string alone after
    // scan_linear_roots_after_densify() returned true. Detect the
    // densify-phase5-linear-scan prefix to fire the right authority.
    //
    // Issue #2673 AC5 (authority table separation): LinearDensifyRootMismatch
    // is its own authority, distinct from #2664 CrossBatchEscape (external-root
    // hard-fail in arena.ixx). Different conditions, different counters.
    if (auth == LinearForceAuthority::None &&
        op.find("densify-phase5-linear-scan") != std::string_view::npos) {
        auth = LinearForceAuthority::LinearDensifyRootMismatch;
    }
    if (auth == LinearForceAuthority::None)
        return false; // zero-cost clean path
    auto& ac = g_typed_mutation_audit_counters;
    const char* deny_kind = "linear-force-rollback";
    switch (auth) {
        case LinearForceAuthority::SynthHardFail:
            // Soft Warning never sets sticky (note_linear_synth_violation
            // only sets linear_synth_hard_fail_ under production || strict).
            clear_linear_synth_hard_fail_pending();
            ac.linear_synth_boundary_force_rollback_total.fetch_add(1, std::memory_order_relaxed);
            ac.linear_synth_boundary_skip_recovery_total.fetch_add(1, std::memory_order_relaxed);
            // Do NOT bump linear_invariant_fail — synthesize phase already owns
            // this logical violation via linear_synth_hard_fail_total (#2357).
            // Early-exit: callers must NOT re-run invariant linear walk for mid.
            deny_kind = "linear-synth-hard-fail";
            break;
        case LinearForceAuthority::PostMutateLinear:
            clear_post_mutate_linear_fail();
            // linear_invariant_fail already bumped by audit walk (#1614) —
            // do not re-bump here (no double-count).
            deny_kind = "linear-post-mutate-fail";
            break;
        case LinearForceAuthority::CrossBatchEscape:
            clear_cross_batch_escape_fail();
            clear_post_mutate_linear_fail();
            // escape counters owned by hard_block_cross_batch_linear_escape
            deny_kind = "linear-cross-batch-escape";
            break;
        case LinearForceAuthority::CrossClosureEscape:
            clear_cross_closure_escape_fail();
            clear_post_mutate_linear_fail();
            // #2563 counters owned by discovery path (no re-bump escape_total)
            deny_kind = "linear-cross-closure-escape";
            break;
        case LinearForceAuthority::LinearDensifyRootMismatch:
            // Issue #2642: Phase 5 post-compact scan found a linear root
            // stale (ownership mirror / EnvFrame lag). Hard path only —
            // Soft path bumps the *_observe_total counter directly without
            // setting the authority (no force-rollback under Soft).
            ac.linear_densify_scan_mismatch_total.fetch_add(1, std::memory_order_relaxed);
            // Clear the pending flag (the scan already bumped the counter).
            clear_linear_densify_root_mismatch_pending();
            deny_kind = "linear-densify-root-mismatch";
            break;
        case LinearForceAuthority::AdtNonExhaustive:
            // Issue #3358: production/Full adt_ok=false uses the unified
            // force entry (same as linear). Soft observes via
            // adt_non_exhaustive_sites_total (audit already bumped
            // adt_exhaustiveness_fail_total — no re-bump).
            clear_adt_non_exhaustive_fail();
            deny_kind = "adt";
            break;
        case LinearForceAuthority::None:
            return false;
    }
    ac.hard_gate_force_rollback_total.fetch_add(1, std::memory_order_relaxed);
    ac.full_strategy_force_rollback_total.fetch_add(1, std::memory_order_relaxed);
    ac.typed_mutation_violations_caught_total.fetch_add(1, std::memory_order_relaxed);
    last_mutate_error_ = format_invariant_deny_reason(deny_kind, capability_tenant_id(), op);
    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
        m->typed_mutation_full_force_rollback_total.fetch_add(1, std::memory_order_relaxed);
        m->typed_mutation_violations_caught_total.fetch_add(1, std::memory_order_relaxed);
    }
    aura_escape_move_gate_clear();
    g_linear_escape_gate_clear_on_rollback_total.fetch_add(1, std::memory_order_relaxed);
    const bool strict = aura::core::sandbox::is_strict();
    if (strict) {
        strict_mutate_hold_.store(1, std::memory_order_relaxed);
        ac.hard_gate_strict_hold_total.fetch_add(1, std::memory_order_relaxed);
    }
    const std::uint64_t mid = stamp_boundary_audit_mid();
    // Issue #4564: typed trail epoch is the Mutation epoch, not defuse.
    const std::uint64_t epoch = ::aura::core::current_mutation_epoch();
    // Issue #2814 M7 audit: close audit_enforcement_gap_total.
    note_invariant_enforcement_ran(mid);
    capture_audit_event_forced(mid, op, classify_kind(op), epoch, epoch, AuditOutcome::Error, 0, 0,
                               static_cast<std::int64_t>(aura_fiber_current_id()), 0);
    // Issue #3319: production (any strategy) / Full always emit joinable SE
    // on linear hard-gate deny. Soft/Off: emit_invariant_deny_se no-ops.
    {
        const auto join_mid = join_audit_and_se_mid(mid);
        if (join_mid != 0)
            emit_invariant_deny_se(join_mid, capability_tenant_id(),
                                   static_cast<std::int64_t>(aura_fiber_current_id()), epoch, op,
                                   deny_kind);
    }
    // Issue #3116: production force-rollback must drop residual CoercionMap
    // + TLS active context even before Guard dtor runs exit(false).
    dual_clear_coercion_state_on_abort();
    return true;
}
bool Evaluator::deny_if_linear_synth_hard_fail(std::string_view op) noexcept {
    // Issue #2514 back-compat → Issue #2545 unified entry (synth sticky only).
    return force_linear_rollback(op, /*precomputed=*/nullptr);
}
// ── Issue #2145: Full/Strict hard-gate before mutate commit ───────────
bool Evaluator::finish_mutate_hard_gate(std::uint64_t nodes_changed, bool linear_ops_present,
                                        std::string_view op) noexcept {
    using namespace aura::compiler::typed_audit;
    auto& ac = g_typed_mutation_audit_counters;
    // Strict hold: deny further mutate until clear_last_mutate_error / clear.
    if (strict_mutate_hold()) {
        last_mutate_error_ =
            format_invariant_deny_reason("strict-hold", capability_tenant_id(), op);
        ac.hard_gate_strict_hold_total.fetch_add(1, std::memory_order_relaxed);
        // Issue #3319: production/Full emit joinable SE even under Sampled.
        const auto mid_hold = stamp_boundary_audit_mid();
        const auto join_hold = join_audit_and_se_mid(mid_hold);
        if (join_hold != 0)
            emit_invariant_deny_se(join_hold, capability_tenant_id(),
                                   static_cast<std::int64_t>(aura_fiber_current_id()),
                                   defuse_version_.load(std::memory_order_relaxed), op,
                                   "strict-hold");
        return false;
    }
    // Issue #2514 / #2545: unified linear force entry — before Sampled
    // skip or soft partial recovery that cannot clear TypeError.
    // All hard-gate linear deny paths route through force_linear_rollback.
    if (force_linear_rollback(op))
        return false;
    // Issue #3699: Production density streak gate → mutate commit false
    // (reuse MutateTypeGate hard face). Soft never arms the pending.
    // Issue #5310: once this check has run, a later sweep in the same
    // boundary must not arm a reject for the next mutate.
    if (typed_audit::production_defaults_active() || mutate_type_gate::is_hard()) {
        if (aura::compiler::castop_density::consume_density_gate_reject_pending()) {
            aura::compiler::castop_density::note_density_decision_closed();
            // Issue #4403: this arm consumes the pending flag, so the Guard
            // belt cannot see density. Note the gate; exit stamps after restore.
            typed_audit::note_boundary_deny_op("density-streak");
            last_mutate_error_ =
                "typecheck after mutate: CastOp density streak gate (production fail-closed)";
            ac.hard_gate_force_rollback_total.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        aura::compiler::castop_density::note_density_decision_closed();
    }
    const bool strict = aura::core::sandbox::is_strict();
    // Issue #2223: force hard-gate when workspace has match sites (Sampled
    // must not under-sample ADT self-mod), mirror linear_ops_present.
    bool match_sites = false;
    if (workspace_flat_) {
        const auto n = match_scan_bound(*workspace_flat_);
        for (aura::ast::NodeId id = 0; id < n; ++id) {
            if (workspace_flat_->has_match_info(id)) {
                match_sites = true;
                break;
            }
        }
    }
    if (!requires_invariant_hard_gate(nodes_changed, linear_ops_present, strict, match_sites,
                                      /*mutate_session=*/true)) {
        ac.hard_gate_sampled_skip_total.fetch_add(1, std::memory_order_relaxed);
        // Soft path still observes truncated reverify when CS is live (AC2).
        (void)boundary_solve_proof_gate(/*hard_gate=*/false, linear_ops_present, nodes_changed);
        return true;
    }
    ac.hard_gate_audits_total.fetch_add(1, std::memory_order_relaxed);
    // Issue #2260: type-proof hard gate before invariant suite.
    bool proof_truncated = false;
    bool proof_force = false;
    bool proof_ok = true;
    if (aura::compiler::typed_audit::g_delta_scope_proof_clean.load()) {
        // Issue #5321: the delta infer already returned SOLVED under the
        // scoped diagnostic face; do not re-solve the unscoped mark set.
        if (::std::getenv("AURA_GATE_TRACE") != nullptr)
            std::fprintf(stderr, "[gate] boundary type-proof skipped (delta scope clean)\n");
    } else {
        proof_ok = boundary_solve_proof_gate(
            /*hard_gate=*/true, linear_ops_present, nodes_changed, &proof_truncated, &proof_force);
    }
    if (!proof_ok || proof_force) {
        last_mutate_error_ = format_invariant_deny_reason("type-proof", capability_tenant_id(), op);
        ac.hard_gate_force_rollback_total.fetch_add(1, std::memory_order_relaxed);
        ac.full_strategy_force_rollback_total.fetch_add(1, std::memory_order_relaxed);
        ac.typed_mutation_violations_caught_total.fetch_add(1, std::memory_order_relaxed);
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
            m->typed_mutation_full_force_rollback_total.fetch_add(1, std::memory_order_relaxed);
            m->typed_mutation_violations_caught_total.fetch_add(1, std::memory_order_relaxed);
        }
        // Issue #2309: hard-gate force-rollback clears the process-wide
        // escape → MoveOp elision gate so a stale "blocked" set from the
        // failed txn can't leak into a subsequent independent mutate
        // (multi-Agent / multi-round). Without this clear, a binding
        // that's no longer escaped post-rollback would still see its
        // MoveOp forced (or vice versa).
        aura_escape_move_gate_clear();
        g_linear_escape_gate_clear_on_rollback_total.fetch_add(1, std::memory_order_relaxed);
        if (strict) {
            strict_mutate_hold_.store(1, std::memory_order_relaxed);
            ac.hard_gate_strict_hold_total.fetch_add(1, std::memory_order_relaxed);
        }
        const std::uint64_t mid0 = stamp_boundary_audit_mid();
        // Issue #4564: typed trail epoch is the Mutation epoch, not defuse.
        const std::uint64_t epoch0 = ::aura::core::current_mutation_epoch();
        // Issue #2814 M7 audit: missing invariant enforcement link
        // before trail write. Call note_invariant_enforcement_ran(mid0)
        // (with the actual mutation_id from this scope, not nchg) before
        // capture_audit_event_forced to close the audit_enforcement_gap_total.
        note_invariant_enforcement_ran(mid0);
        capture_audit_event_forced(mid0, op, classify_kind(op), epoch0, epoch0, AuditOutcome::Error,
                                   0, static_cast<std::uint32_t>(nodes_changed),
                                   static_cast<std::int64_t>(aura_fiber_current_id()), 0);
        // Issue #3319: production/Full emit joinable SE on type-proof deny.
        {
            const auto join_mid = join_audit_and_se_mid(mid0);
            if (join_mid != 0)
                emit_invariant_deny_se(join_mid, capability_tenant_id(),
                                       static_cast<std::int64_t>(aura_fiber_current_id()), epoch0,
                                       op, "type-proof");
        }
        return false;
    }
    const std::uint64_t mid = stamp_boundary_audit_mid();
    // Issue #4564: typed trail epoch is the Mutation epoch, not defuse.
    const std::uint64_t epoch = ::aura::core::current_mutation_epoch();
    InvariantAuditResult r{};
    // Always run type + linear suite under hard gate (not Sampled-gated).
    const bool inv_ok = run_typed_mutation_invariant_audit(mid, op, 0, epoch, epoch,
                                                           /*composite_mode=*/false, &r);
    // Extra: use-after-move / Moved live roots (non-composite still needs this).
    InvariantAuditResult esc{};
    if (hard_block_cross_batch_linear_escape(esc)) {
        r.linear_ok = false;
        r.cross_batch_linear_escape = true;
        ac.linear_escape_commit_blocked_total.fetch_add(1, std::memory_order_relaxed);
    }
    // Full path: partial recovery before final deny (#2029).
    bool ok = inv_ok && r.all_ok() && !esc.cross_batch_linear_escape;
    if (!ok && (get_strategy() == AuditStrategy::Full || strict)) {
        ac.partial_recovery_attempt_total.fetch_add(1, std::memory_order_relaxed);
        if (!r.linear_ok || r.cross_batch_linear_escape) {
            ac.partial_recovery_linear_total.fetch_add(1, std::memory_order_relaxed);
            (void)linear_post_mutate_enforce_all();
            (void)enforce_linear_boundary_consistency(kLinearGcRootAuditTypedMutate,
                                                      /*mark_all_linear=*/true);
        }
        if (!r.type_ok) {
            ac.partial_recovery_type_total.fetch_add(1, std::memory_order_relaxed);
            (void)run_post_mutate_typecheck_no_lock();
        }
        if (!r.provenance_ok) {
            ac.partial_recovery_provenance_total.fetch_add(1, std::memory_order_relaxed);
            if (workspace_flat_)
                workspace_flat_->restamp_all_node_generations();
            (void)restamp_pinned_stable_refs();
            (void)post_mutation_reflect_validate();
        }
        // Issue #2223: ADT renarrow / revalidate recovery category.
        if (!r.adt_ok) {
            ac.partial_recovery_adt_total.fetch_add(1, std::memory_order_relaxed);
            partial_recover_adt_exhaustiveness(mid);
        }
        InvariantAuditResult after{};
        const bool after_ok = run_typed_mutation_invariant_audit(
            mid, "hard-gate-partial-recover", 0, epoch, epoch, /*composite_mode=*/false, &after);
        InvariantAuditResult esc2{};
        if (hard_block_cross_batch_linear_escape(esc2)) {
            after.cross_batch_linear_escape = true;
            after.linear_ok = false;
        }
        ok = after_ok && after.all_ok() && !esc2.cross_batch_linear_escape;
        if (ok)
            ac.partial_recovery_success_total.fetch_add(1, std::memory_order_relaxed);
        else
            ac.partial_recovery_fail_total.fetch_add(1, std::memory_order_relaxed);
    }
    if (ok)
        return true;
    // Issue #2545: linear axes force through unified entry (single counter
    // ownership; no double-count with linear_invariant_fail already bumped).
    // Prefer post-recovery sticky/result (classify peeks sticky first).
    if (esc.cross_batch_linear_escape || r.cross_batch_linear_escape)
        r.cross_batch_linear_escape = true;
    if (force_linear_rollback(op, &r) || force_linear_rollback(op))
        return false;
    // Deny: remaining non-linear axes (type / provenance). ADT under
    // production/Full is AdtNonExhaustive in the authority table (#3358);
    // Sampled hard-gate without production still falls through here.
    std::string_view kind = "invariant";
    if (!r.adt_ok)
        kind = "adt";
    else if (!r.type_ok)
        kind = "type";
    else if (!r.provenance_ok)
        kind = "provenance";
    last_mutate_error_ = format_invariant_deny_reason(kind, capability_tenant_id(), op);
    ac.hard_gate_force_rollback_total.fetch_add(1, std::memory_order_relaxed);
    ac.full_strategy_force_rollback_total.fetch_add(1, std::memory_order_relaxed);
    ac.typed_mutation_violations_caught_total.fetch_add(1, std::memory_order_relaxed);
    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
        m->typed_mutation_full_force_rollback_total.fetch_add(1, std::memory_order_relaxed);
        m->typed_mutation_violations_caught_total.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #2309: see the matching clear site at the boundary_solve_proof_gate
    // reject branch above — same fix applied here so a failed typed-mutation
    // audit (Full / Strict) doesn't leak its escape gate into the next mutate.
    aura_escape_move_gate_clear();
    g_linear_escape_gate_clear_on_rollback_total.fetch_add(1, std::memory_order_relaxed);
    // Strict sandbox: hold further mutate until clear.
    if (strict) {
        strict_mutate_hold_.store(1, std::memory_order_relaxed);
        ac.hard_gate_strict_hold_total.fetch_add(1, std::memory_order_relaxed);
    }
    // Trail: Error outcome for Strict / hard fail (Agent audit surface).
    // Issue #2814 M7 audit: close audit_enforcement_gap_total.
    note_invariant_enforcement_ran(mid);
    capture_audit_event_forced(mid, op, classify_kind(op), epoch, epoch, AuditOutcome::Error, 0,
                               static_cast<std::uint32_t>(nodes_changed),
                               static_cast<std::int64_t>(aura_fiber_current_id()), 0);
    // Issue #3319: production/Full emit joinable SE on hard-gate deny.
    {
        const auto join_mid = join_audit_and_se_mid(mid);
        if (join_mid != 0)
            emit_invariant_deny_se(join_mid, capability_tenant_id(),
                                   static_cast<std::int64_t>(aura_fiber_current_id()), epoch, op,
                                   kind);
    }
    return false;
}
// ── Issue #2144: Guard-exit selective predicate-memo + occurrence ─────
std::uint64_t Evaluator::current_cache_epoch() const noexcept {
    return defuse_version_.load(std::memory_order_relaxed);
}
void Evaluator::destroy_guard_infer_engine() noexcept {
    // The engine holds a reference to the collector: drop it first.
    guard_infer_engine_opaque_.reset();
    guard_infer_diag_opaque_.reset();
    guard_infer_registry_gen_ = 0;
}
// Issue #2552: joint OccurrenceGoal + type_dep epoch fence after successful
// steal restamp or Moving densify. Soft free when no live TypeChecker
// (single null checks). Advances past current cache_epoch so post-steal
// solve_delta cannot seed from pre-steal goals stamped at the old epoch.
void Evaluator::note_type_freshness_after_steal_or_densify() noexcept {
    auto fence_one = [this](void* opaque) noexcept {
        if (!opaque)
            return;
        auto* tc = static_cast<TypeChecker*>(opaque);
        if (compiler_metrics_)
            tc->set_metrics(compiler_metrics_);
        auto target = defuse_version_.load(std::memory_order_relaxed);
        if (target == 0)
            target = 1;
        const auto cur = tc->cache_epoch();
        if (target <= cur)
            target = cur + 1;
        (void)tc->note_steal_or_densify_epoch_fence(target);
    };
    fence_one(commit_type_checker_opaque_);
    if (persistent_typechecker_opaque_ &&
        persistent_typechecker_opaque_.get() != commit_type_checker_opaque_)
        fence_one(persistent_typechecker_opaque_.get());
}
// Issue #2609: pure hard-AND residual + linear force + type fence.
// Priority residual > linear > type (matches issue body). Zero cost when
// residual_zero && linear None && fence applied (three cheap checks).
Evaluator::LinearTypeProvenanceAxis
Evaluator::evaluate_linear_type_provenance_hard_and(bool residual_zero,
                                                    bool type_fence_applied) const noexcept {
    if (!residual_zero)
        return LinearTypeProvenanceAxis::ResidualGcDefer;
    if (classify_linear_force() != LinearForceAuthority::None)
        return LinearTypeProvenanceAxis::LinearForcePending;
    if (!type_fence_applied)
        return LinearTypeProvenanceAxis::TypeFenceMiss;
    return LinearTypeProvenanceAxis::Ok;
}
// Issue #2180: long-lived TypeChecker for composite commit CS reuse.
void Evaluator::destroy_commit_type_checker() noexcept {
    // If commit TC is an alias of the #2220 persistent TC, only null the
    // commit pointer (persistent owns the heap object).
    // An alias owns nothing (commit_type_checker_owned_ is empty then).
    commit_type_checker_opaque_ = nullptr;
    commit_type_checker_owned_.reset();
    commit_occurrence_vars_opaque_.reset();
    commit_tc_registry_gen_ = 0;
    commit_cs_live_ = false;
}
// Issue #2220: long-lived TypeChecker for multi-round Agent mutate.
void Evaluator::destroy_persistent_typechecker() noexcept {
    if (persistent_typechecker_opaque_) {
        // Drop commit alias first so we don't double-delete.
        if (commit_type_checker_opaque_ == persistent_typechecker_opaque_.get()) {
            commit_type_checker_opaque_ = nullptr;
            commit_cs_live_ = false;
        }
        persistent_typechecker_opaque_.reset();
    }
    persistent_tc_registry_gen_ = 0;
    persistent_tc_workspace_gen_ = 0;
}
void Evaluator::invalidate_persistent_typechecker() noexcept {
    if (!persistent_typechecker_opaque_ && !commit_type_checker_opaque_)
        return;
    destroy_persistent_typechecker();
    // Also drop a non-aliased commit TC (legacy path).
    destroy_commit_type_checker();
    ++persistent_tc_invalidate_total_;
    if (compiler_metrics_) {
        auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
        m->typecheck_persistent_invalidate_total.fetch_add(1, std::memory_order_relaxed);
    }
}
void* Evaluator::ensure_typechecker() noexcept {
    try {
        auto* reg_raw = ensure_type_registry();
        if (!reg_raw)
            return nullptr;
        auto* reg = static_cast<aura::core::TypeRegistry*>(reg_raw);
        const auto reg_gen = type_registry_generation();
        const auto ws_gen = workspace_flat_generation();
        if (persistent_typechecker_opaque_ &&
            (persistent_tc_registry_gen_ != reg_gen || persistent_tc_workspace_gen_ != ws_gen)) {
            invalidate_persistent_typechecker();
        }
        if (!persistent_typechecker_opaque_) {
            auto owned_tc = std::make_unique<TypeChecker>(*reg);
            auto* tc = owned_tc.get();
            if (compiler_metrics_)
                tc->set_metrics(compiler_metrics_);
            if (!declared_type_sigs_.empty()) {
                std::unordered_map<std::string, std::string, aura::core::TransparentStringHash,
                                   std::equal_to<>>
                    sig_map;
                std::unordered_map<std::string, std::string, aura::core::TransparentStringHash,
                                   std::equal_to<>>
                    mod_src_map;
                for (auto& [name, decl] : declared_type_sigs_) {
                    sig_map[name] = decl.type_str;
                    if (!decl.module_file.empty())
                        mod_src_map[name] = decl.module_file;
                }
                tc->inject_type_sigs(sig_map, mod_src_map);
            }
            persistent_typechecker_opaque_ = aura::core::adopt_opaque(std::move(owned_tc));
            persistent_tc_registry_gen_ = reg_gen;
            persistent_tc_workspace_gen_ = ws_gen;
            ++persistent_tc_create_total_;
            if (compiler_metrics_) {
                auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
                m->typecheck_persistent_create_total.fetch_add(1, std::memory_order_relaxed);
                m->typecheck_persistent_wired.store(1, std::memory_order_relaxed);
            }
        } else {
            ++persistent_tc_reuse_total_;
            if (compiler_metrics_) {
                auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
                m->typecheck_persistent_reuse_total.fetch_add(1, std::memory_order_relaxed);
            }
        }
        auto* tc = static_cast<TypeChecker*>(persistent_typechecker_opaque_.get());
        if (compiler_metrics_)
            tc->set_metrics(compiler_metrics_);
        // Epoch for cs_cache_ / predicate memo invalidation (#168 / #2065).
        tc->set_cache_epoch(defuse_version_.load(std::memory_order_relaxed));
        // Issue #4397: every ensure caller typechecks against live primitives.
        tc->set_registered_prim_probe(&prim_name_registered, &primitives_);
        // Issue #4540: an open lightweight checkpoint copies this checker's
        // CS high-water before infer writes it (once per checker).
        capture_lightweight_abort_cs(persistent_typechecker_opaque_.get());
        return persistent_typechecker_opaque_.get();
    } catch (...) {
        // [SILENCE-PRIM] ensure is best-effort; callers fall back to stack TC.
        return nullptr;
    }
}
std::size_t
Evaluator::plant_commit_occurrence_preds_for_test(std::span<const std::uint32_t> preds) noexcept {
    auto* reg_raw = ensure_type_registry();
    if (!reg_raw)
        return 0;
    auto* reg = static_cast<aura::core::TypeRegistry*>(reg_raw);
    const auto reg_gen = type_registry_generation();
    if (commit_type_checker_opaque_ && commit_tc_registry_gen_ != reg_gen)
        destroy_commit_type_checker();
    if (!commit_type_checker_opaque_) {
        auto owned_tc = std::make_unique<TypeChecker>(*reg);
        auto* tc = owned_tc.get();
        if (compiler_metrics_)
            tc->set_metrics(compiler_metrics_);
        commit_type_checker_owned_ = aura::core::adopt_opaque(std::move(owned_tc));
        commit_type_checker_opaque_ = tc;
        commit_tc_registry_gen_ = reg_gen;
    }
    auto* tc =
        static_cast<TypeChecker*>(commit_type_checker_opaque_.load(std::memory_order_acquire));
    auto& cs = tc->constraint_system();
    for (const auto pred : preds)
        cs.note_occurrence_goal({}, {}, pred, /*mut=*/0, /*epoch=*/0);
    return cs.occurrence_goals_size();
}
void Evaluator::stash_partial_constraint_state(void* type_checker_opaque) noexcept {
    if (!type_checker_opaque)
        return;
    try {
        std::scoped_lock state_lock(typecheck_state_mtx_);
        auto* src = static_cast<TypeChecker*>(type_checker_opaque);
        auto* reg_raw = ensure_type_registry();
        if (!reg_raw)
            return;
        auto* reg = static_cast<aura::core::TypeRegistry*>(reg_raw);
        const auto reg_gen = type_registry_generation();
        // Issue #2220: when source is the persistent TypeChecker, alias it as
        // the commit TC so composite_txn_commit solves the same CS (not empty).
        if (type_checker_opaque == persistent_typechecker_opaque_.get()) {
            // Drop a non-aliased prior commit TC if any.
            commit_type_checker_owned_.reset();
            commit_type_checker_opaque_ = persistent_typechecker_opaque_.get();
            commit_tc_registry_gen_ = reg_gen;
            if (!commit_occurrence_vars_opaque_)
                commit_occurrence_vars_opaque_ =
                    aura::core::adopt_opaque(std::make_unique<std::vector<aura::core::TypeId>>());
            auto* occ =
                static_cast<std::vector<aura::core::TypeId>*>(commit_occurrence_vars_opaque_.get());
            *occ = src->last_occurrence_vars();
            commit_cs_live_ = src->last_type_export_authoritative() &&
                              (src->commit_cs_has_work() || src->last_partial_cs_live() ||
                               src->constraint_system().is_dirty() ||
                               src->constraint_system().touched_roots_size() > 0 || !occ->empty());
            return;
        }
        if (commit_type_checker_opaque_ && commit_tc_registry_gen_ != reg_gen)
            destroy_commit_type_checker();
        if (!commit_type_checker_opaque_) {
            auto owned_tc = std::make_unique<TypeChecker>(*reg);
            auto* tc = owned_tc.get();
            if (compiler_metrics_)
                tc->set_metrics(compiler_metrics_);
            commit_type_checker_owned_ = aura::core::adopt_opaque(std::move(owned_tc));
            commit_type_checker_opaque_ = tc;
            commit_tc_registry_gen_ = reg_gen;
        }
        auto* dst =
            static_cast<TypeChecker*>(commit_type_checker_opaque_.load(std::memory_order_acquire));
        if (compiler_metrics_)
            dst->set_metrics(compiler_metrics_);
        // Import solve_delta_cs_ (already received engine marks in partial).
        dst->constraint_system().import_delta_marks_from(src->constraint_system());
        for (const auto& t : src->last_occurrence_vars()) {
            if (t.valid())
                dst->constraint_system().mark_touched_on_delta(t, /*occurrence_narrow=*/true);
        }
        // Stash occurrence span for solve_delta_occurrence call.
        if (!commit_occurrence_vars_opaque_)
            commit_occurrence_vars_opaque_ =
                aura::core::adopt_opaque(std::make_unique<std::vector<aura::core::TypeId>>());
        auto* occ =
            static_cast<std::vector<aura::core::TypeId>*>(commit_occurrence_vars_opaque_.get());
        *occ = src->last_occurrence_vars();
        commit_cs_live_ = src->last_type_export_authoritative() &&
                          (src->commit_cs_has_work() || src->last_partial_cs_live() ||
                           dst->constraint_system().is_dirty() ||
                           dst->constraint_system().touched_roots_size() > 0 || !occ->empty());
    } catch (...) {
        // [SILENCE-PRIM] stash is best-effort; commit falls back to empty CS.
    }
}
// Issue #2223: Full-strategy ADT renarrow + revalidate (partial recovery).
// Best-effort: renarrow does not synthesize missing match clauses; re-audit
// must still see adt_ok for commit to continue.
void Evaluator::partial_recover_adt_exhaustiveness(std::uint64_t mutation_id) noexcept {
    try {
        void* reg_raw = type_registry_.load(std::memory_order_relaxed);
        if (!workspace_flat_ || !workspace_pool_ || !reg_raw)
            return;
        auto& flat = *workspace_flat_;
        auto& pool = *workspace_pool_;
        auto& reg = *static_cast<aura::core::TypeRegistry*>(reg_raw);
        std::vector<aura::ast::NodeId> roots;
        for (const auto& rec : flat.all_mutations()) {
            if (rec.target_node != 0)
                roots.push_back(rec.target_node);
            if (rec.parent_id != 0)
                roots.push_back(rec.parent_id);
        }
        if (roots.empty() && flat.root != 0)
            roots.push_back(flat.root);
        // Issue #3045: force containing match sites into the dirty cone
        // even when Agent under-marked (constructor / arm only). Quiet
        // when roots have no ADT ancestor. Production Hard reject stays
        // on mutate_type_gate + the invariant walk above.
        (void)force_adt_exhaust_undermark_into_cone(flat, pool, reg, roots, nullptr,
                                                    compiler_metrics_);
        (void)selective_adt_guardshape_renarrow(flat, pool, reg, roots, compiler_metrics_);
        aura::ast::MutationRecord stub{};
        stub.mutation_id = mutation_id;
        revalidate_adt_typed_mutation_scope(flat, pool, reg, roots, stub, current_cache_epoch(),
                                            compiler_metrics_);
    } catch (...) {
        // [SILENCE-PRIM] ADT recovery best-effort
    }
}
// Issue #2672: drift-injection soak for #2646 cone-truncate outside-cone
// invalidate. Test-only helper — drives the process-wide #2621
// commit_readiness gate via typed_audit::publish_partial_cone_truncate.
// Per-engine state (last_partial_cone_truncated_ +
// last_partial_cone_dropped_) is set inside infer_flat_partial's
// cone-truncate branch (type_checker_impl.cpp:8035-8066); the
// process-global atomic is what the gate actually reads. The
// InferenceEngine is intentionally short-lived (per infer_flat
// call) per the TypeChecker::IncrementalStats comment in
// type_checker.ixx, so it cannot be reached from outside an active
// infer_flat call. Driving the gate directly keeps the helper
// hermetic with no production cost outside test builds. AC1/AC2
// drives the existing #2646 wiring; AC4 ordering invariant
// (outside invalidate AFTER #2622 sync) is preserved unchanged.
void Evaluator::force_partial_cone_truncate_for_test(std::uint64_t dropped_count) noexcept {
    try {
        aura::compiler::typed_audit::publish_partial_cone_truncate(/*truncated=*/true,
                                                                   dropped_count, /*fanout=*/0);
    } catch (...) {
        // [SILENCE-PRIM] test helper
    }
}
// Issue #2898: stage free unbound TypeVar as required_solved (AC1 fail path).
void Evaluator::stage_composite_required_unbound_var_for_test() noexcept {
    try {
        auto* reg_raw = ensure_type_registry();
        if (!reg_raw)
            return;
        auto* reg = static_cast<aura::core::TypeRegistry*>(reg_raw);
        const auto reg_gen = type_registry_generation();
        if (commit_type_checker_opaque_ && commit_tc_registry_gen_ != reg_gen)
            destroy_commit_type_checker();
        if (!commit_type_checker_opaque_) {
            auto owned_tc = std::make_unique<TypeChecker>(*reg);
            auto* tc = owned_tc.get();
            if (compiler_metrics_)
                tc->set_metrics(compiler_metrics_);
            commit_type_checker_owned_ = aura::core::adopt_opaque(std::move(owned_tc));
            commit_type_checker_opaque_ = tc;
            commit_tc_registry_gen_ = reg_gen;
        }
        auto* tc =
            static_cast<TypeChecker*>(commit_type_checker_opaque_.load(std::memory_order_acquire));
        auto& cs = tc->constraint_system();
        const auto t = cs.fresh_var(); // unbound free var
        typed_audit::CompositeRequiredTypeId rid{t.index, t.generation};
        typed_audit::set_composite_required_solved(
            std::span<const typed_audit::CompositeRequiredTypeId>(&rid, 1));
        commit_cs_live_ = true;
    } catch (...) {
        // [SILENCE-PRIM] test helper
    }
}
// Issue #2983: stage unbound touched TypeVar WITHOUT setting required
// (empty-span under-mark). Production auto-fill should pick it up.
void Evaluator::stage_composite_touched_unbound_for_test() noexcept {
    try {
        auto* reg_raw = ensure_type_registry();
        if (!reg_raw)
            return;
        auto* reg = static_cast<aura::core::TypeRegistry*>(reg_raw);
        const auto reg_gen = type_registry_generation();
        if (commit_type_checker_opaque_ && commit_tc_registry_gen_ != reg_gen)
            destroy_commit_type_checker();
        if (!commit_type_checker_opaque_) {
            auto owned_tc = std::make_unique<TypeChecker>(*reg);
            auto* tc = owned_tc.get();
            if (compiler_metrics_)
                tc->set_metrics(compiler_metrics_);
            commit_type_checker_owned_ = aura::core::adopt_opaque(std::move(owned_tc));
            commit_type_checker_opaque_ = tc;
            commit_tc_registry_gen_ = reg_gen;
        }
        auto* tc =
            static_cast<TypeChecker*>(commit_type_checker_opaque_.load(std::memory_order_acquire));
        auto& cs = tc->constraint_system();
        const auto t = cs.fresh_var();
        cs.mark_touched_on_delta(t, /*occurrence_narrow=*/true);
        typed_audit::clear_composite_required_solved();
        commit_cs_live_ = true;
        if (!commit_occurrence_vars_opaque_)
            commit_occurrence_vars_opaque_ =
                aura::core::adopt_opaque(std::make_unique<std::vector<aura::core::TypeId>>());
        auto* occ =
            static_cast<std::vector<aura::core::TypeId>*>(commit_occurrence_vars_opaque_.get());
        occ->clear();
        occ->push_back(t);
    } catch (...) {
        // [SILENCE-PRIM] test helper
    }
}
// Issue #2983: stage N unbound touched TypeVars (cap / overflow test).
void Evaluator::stage_composite_touched_n_for_test(std::uint32_t n) noexcept {
    try {
        auto* reg_raw = ensure_type_registry();
        if (!reg_raw)
            return;
        auto* reg = static_cast<aura::core::TypeRegistry*>(reg_raw);
        const auto reg_gen = type_registry_generation();
        if (commit_type_checker_opaque_ && commit_tc_registry_gen_ != reg_gen)
            destroy_commit_type_checker();
        if (!commit_type_checker_opaque_) {
            auto owned_tc = std::make_unique<TypeChecker>(*reg);
            auto* tc = owned_tc.get();
            if (compiler_metrics_)
                tc->set_metrics(compiler_metrics_);
            commit_type_checker_owned_ = aura::core::adopt_opaque(std::move(owned_tc));
            commit_type_checker_opaque_ = tc;
            commit_tc_registry_gen_ = reg_gen;
        }
        auto* tc =
            static_cast<TypeChecker*>(commit_type_checker_opaque_.load(std::memory_order_acquire));
        auto& cs = tc->constraint_system();
        typed_audit::clear_composite_required_solved();
        if (!commit_occurrence_vars_opaque_)
            commit_occurrence_vars_opaque_ =
                aura::core::adopt_opaque(std::make_unique<std::vector<aura::core::TypeId>>());
        auto* occ =
            static_cast<std::vector<aura::core::TypeId>*>(commit_occurrence_vars_opaque_.get());
        occ->clear();
        const auto want = n == 0 ? 0u : n;
        occ->reserve(want);
        for (std::uint32_t i = 0; i < want; ++i) {
            const auto t = cs.fresh_var();
            cs.mark_touched_on_delta(t, /*occurrence_narrow=*/true);
            occ->push_back(t);
        }
        commit_cs_live_ = true;
    } catch (...) {
        // [SILENCE-PRIM] test helper
    }
}
// Issue #2898: stage TypeVar bound to int as required_solved (green path).
void Evaluator::stage_composite_required_bound_var_for_test() noexcept {
    try {
        auto* reg_raw = ensure_type_registry();
        if (!reg_raw)
            return;
        auto* reg = static_cast<aura::core::TypeRegistry*>(reg_raw);
        const auto reg_gen = type_registry_generation();
        if (commit_type_checker_opaque_ && commit_tc_registry_gen_ != reg_gen)
            destroy_commit_type_checker();
        if (!commit_type_checker_opaque_) {
            auto owned_tc = std::make_unique<TypeChecker>(*reg);
            auto* tc = owned_tc.get();
            if (compiler_metrics_)
                tc->set_metrics(compiler_metrics_);
            commit_type_checker_owned_ = aura::core::adopt_opaque(std::move(owned_tc));
            commit_type_checker_opaque_ = tc;
            commit_tc_registry_gen_ = reg_gen;
        }
        auto* tc =
            static_cast<TypeChecker*>(commit_type_checker_opaque_.load(std::memory_order_acquire));
        auto& cs = tc->constraint_system();
        const auto t = cs.fresh_var();
        cs.add_delta({Constraint::EQUAL, t, reg->int_type()});
        (void)cs.solve_delta();
        typed_audit::CompositeRequiredTypeId rid{t.index, t.generation};
        typed_audit::set_composite_required_solved(
            std::span<const typed_audit::CompositeRequiredTypeId>(&rid, 1));
        commit_cs_live_ = true;
    } catch (...) {
        // [SILENCE-PRIM] test helper
    }
}
// Issue #2671: drift-injection soak for OccurrenceGoal refined consistency.
// Hermetic test-only helper — seeds two live OccurrenceGoal rows on the
// same UF rep (same var) with incompatible refined (int vs string). The
// existing #2644 check_occurrence_refined_consistency() groups goals by
// UF rep and detects bidirectional consistent_unify failure → drift.
// composite_txn_commit routes Soft observe vs Full/strict reject based on
// typed_audit::production_defaults_active(); see evaluator_typecheck.cpp
// composite_txn_commit for the gating logic. No production cost outside
// test builds (helper only called from test_composite_commit_cs_reuse.cpp).
void Evaluator::inject_commit_occurrence_drift_for_test() noexcept {
    try {
        auto* reg_raw = ensure_type_registry();
        if (!reg_raw)
            return;
        auto* reg = static_cast<aura::core::TypeRegistry*>(reg_raw);
        const auto reg_gen = type_registry_generation();
        if (commit_type_checker_opaque_ && commit_tc_registry_gen_ != reg_gen)
            destroy_commit_type_checker();
        if (!commit_type_checker_opaque_) {
            auto owned_tc = std::make_unique<TypeChecker>(*reg);
            auto* tc = owned_tc.get();
            if (compiler_metrics_)
                tc->set_metrics(compiler_metrics_);
            commit_type_checker_owned_ = aura::core::adopt_opaque(std::move(owned_tc));
            commit_type_checker_opaque_ = tc;
            commit_tc_registry_gen_ = reg_gen;
        }
        auto* tc =
            static_cast<TypeChecker*>(commit_type_checker_opaque_.load(std::memory_order_acquire));
        auto& cs = tc->constraint_system();
        const auto t = cs.fresh_var();
        // Same UF rep (same var `t`), incompatible refined (int vs string).
        // Both rows land in occurrence_goals_; check_occurrence_refined_
        // consistency() groups by UF rep, sees bidirectional consistent_
        // unify failure, returns false → composite_txn_commit observes or
        // rejects per production_defaults_active().
        cs.note_occurrence_goal(t, reg->int_type(), /*pred=*/0,
                                /*mid=*/2671, /*epoch=*/0);
        cs.note_occurrence_goal(t, reg->string_type(), /*pred=*/0,
                                /*mid=*/2672, /*epoch=*/0);
        commit_cs_live_ = true;
    } catch (...) {
        // [SILENCE-PRIM] test helper
    }
}
void Evaluator::inject_commit_cs_type_conflict_for_test() noexcept {
    try {
        auto* reg_raw = ensure_type_registry();
        if (!reg_raw)
            return;
        auto* reg = static_cast<aura::core::TypeRegistry*>(reg_raw);
        const auto reg_gen = type_registry_generation();
        if (commit_type_checker_opaque_ && commit_tc_registry_gen_ != reg_gen)
            destroy_commit_type_checker();
        if (!commit_type_checker_opaque_) {
            auto owned_tc = std::make_unique<TypeChecker>(*reg);
            auto* tc = owned_tc.get();
            if (compiler_metrics_)
                tc->set_metrics(compiler_metrics_);
            commit_type_checker_owned_ = aura::core::adopt_opaque(std::move(owned_tc));
            commit_type_checker_opaque_ = tc;
            commit_tc_registry_gen_ = reg_gen;
        }
        auto* tc =
            static_cast<TypeChecker*>(commit_type_checker_opaque_.load(std::memory_order_acquire));
        auto& cs = tc->constraint_system();
        const auto t = cs.fresh_var();
        cs.add_delta({Constraint::EQUAL, t, reg->int_type()});
        (void)cs.solve_delta();
        // Second delta conflicts — remains dirty for next solve_delta_occurrence.
        cs.add_delta({Constraint::EQUAL, t, reg->string_type()});
        commit_cs_live_ = true;
    } catch (...) {
        // [SILENCE-PRIM] test helper
    }
}
// Issue #2260: force truncated_reverify on next solve_delta_occurrence.
// Mirrors test_adaptive_reverify_limit AC2 setup (low limit + clean fan-out).
void Evaluator::inject_commit_cs_truncated_reverify_for_test() noexcept {
    try {
        auto* reg_raw = ensure_type_registry();
        if (!reg_raw)
            return;
        auto* reg = static_cast<aura::core::TypeRegistry*>(reg_raw);
        const auto reg_gen = type_registry_generation();
        if (commit_type_checker_opaque_ && commit_tc_registry_gen_ != reg_gen)
            destroy_commit_type_checker();
        if (!commit_type_checker_opaque_) {
            auto owned_tc = std::make_unique<TypeChecker>(*reg);
            auto* tc = owned_tc.get();
            if (compiler_metrics_)
                tc->set_metrics(compiler_metrics_);
            commit_type_checker_owned_ = aura::core::adopt_opaque(std::move(owned_tc));
            commit_type_checker_opaque_ = tc;
            commit_tc_registry_gen_ = reg_gen;
        }
        auto* tc =
            static_cast<TypeChecker*>(commit_type_checker_opaque_.load(std::memory_order_acquire));
        auto& cs = tc->constraint_system();
        // Pin reverify limit low so clean fan-out truncates, and stamp
        // a sticky truncated face so anti-starve full-solve cannot
        // silent-green the #2260 hard-gate.
        cs.force_reverify_limit_for_test(8);
        cs.force_truncated_reverify_for_test();
        g_commit_cs_truncated_inject_pending = true;
        auto shared = cs.fresh_var();
        cs.mark_touched_on_delta(shared, /*occurrence_narrow=*/false);
        for (int i = 0; i < ::aura::scale::kForty; ++i) {
            auto o = cs.fresh_var();
            Constraint c;
            c.kind = Constraint::EQUAL;
            c.lhs = shared;
            c.rhs = o;
            cs.add(c);
        }
        // Dirty delta so solve_delta / occurrence runs reverify.
        Constraint d2;
        d2.kind = Constraint::EQUAL;
        d2.lhs = cs.fresh_var();
        d2.rhs = cs.fresh_var();
        d2.source_mutation_id = 2260;
        cs.add_delta(d2);
        cs.mark_touched_on_delta(d2.lhs, false);
        commit_cs_live_ = true;
        if (!commit_occurrence_vars_opaque_)
            commit_occurrence_vars_opaque_ =
                aura::core::adopt_opaque(std::make_unique<std::vector<aura::core::TypeId>>());
        auto* occ =
            static_cast<std::vector<aura::core::TypeId>*>(commit_occurrence_vars_opaque_.get());
        occ->clear();
        occ->push_back(shared);
    } catch (...) {
        // [SILENCE-PRIM] test helper
    }
}
// Issue #2221: seed commit CS with incomplete / complete last_blame_chain.
void Evaluator::inject_commit_cs_incomplete_blame_for_test() noexcept {
    try {
        auto* reg_raw = ensure_type_registry();
        if (!reg_raw)
            return;
        auto* reg = static_cast<aura::core::TypeRegistry*>(reg_raw);
        const auto reg_gen = type_registry_generation();
        if (commit_type_checker_opaque_ && commit_tc_registry_gen_ != reg_gen)
            destroy_commit_type_checker();
        if (!commit_type_checker_opaque_) {
            auto owned_tc = std::make_unique<TypeChecker>(*reg);
            auto* tc = owned_tc.get();
            if (compiler_metrics_)
                tc->set_metrics(compiler_metrics_);
            commit_type_checker_owned_ = aura::core::adopt_opaque(std::move(owned_tc));
            commit_type_checker_opaque_ = tc;
            commit_tc_registry_gen_ = reg_gen;
        }
        auto* tc =
            static_cast<TypeChecker*>(commit_type_checker_opaque_.load(std::memory_order_acquire));
        tc->force_last_blame_incomplete_for_test(/*mutation_id=*/2221, /*node=*/1);
        commit_cs_live_ = true;
    } catch (...) {
        // [SILENCE-PRIM] test helper
    }
}
void Evaluator::inject_commit_cs_complete_blame_for_test() noexcept {
    try {
        auto* reg_raw = ensure_type_registry();
        if (!reg_raw)
            return;
        auto* reg = static_cast<aura::core::TypeRegistry*>(reg_raw);
        const auto reg_gen = type_registry_generation();
        if (commit_type_checker_opaque_ && commit_tc_registry_gen_ != reg_gen)
            destroy_commit_type_checker();
        if (!commit_type_checker_opaque_) {
            auto owned_tc = std::make_unique<TypeChecker>(*reg);
            auto* tc = owned_tc.get();
            if (compiler_metrics_)
                tc->set_metrics(compiler_metrics_);
            commit_type_checker_owned_ = aura::core::adopt_opaque(std::move(owned_tc));
            commit_type_checker_opaque_ = tc;
            commit_tc_registry_gen_ = reg_gen;
        }
        auto* tc =
            static_cast<TypeChecker*>(commit_type_checker_opaque_.load(std::memory_order_acquire));
        tc->force_last_blame_complete_for_test(/*mutation_id=*/2221, /*pred=*/7, /*node=*/3);
        commit_cs_live_ = true;
    } catch (...) {
        // [SILENCE-PRIM] test helper
    }
}
// Issue #4171: seed live commit TC with an EMPTY last_blame_chain and —
// by default — residual CS work so commit_cs_has_work() reports the
// mutated face. This is the vacuous-empty-after-mutate state the live
// fill previously treated as blame_ok (silent provenance gap under
// Production blame_hard). with_cs_work=false keeps the CS quiet so the
// vacuous-not-mutated arm (blame moot → ok) stays pinned.
void Evaluator::inject_commit_cs_empty_blame_for_test(bool with_cs_work) noexcept {
    try {
        auto* reg_raw = ensure_type_registry();
        if (!reg_raw)
            return;
        auto* reg = static_cast<aura::core::TypeRegistry*>(reg_raw);
        const auto reg_gen = type_registry_generation();
        if (commit_type_checker_opaque_ && commit_tc_registry_gen_ != reg_gen)
            destroy_commit_type_checker();
        if (!commit_type_checker_opaque_) {
            auto owned_tc = std::make_unique<TypeChecker>(*reg);
            auto* tc = owned_tc.get();
            if (compiler_metrics_)
                tc->set_metrics(compiler_metrics_);
            commit_type_checker_owned_ = aura::core::adopt_opaque(std::move(owned_tc));
            commit_type_checker_opaque_ = tc;
            commit_tc_registry_gen_ = reg_gen;
        }
        auto* tc =
            static_cast<TypeChecker*>(commit_type_checker_opaque_.load(std::memory_order_acquire));
        tc->force_last_blame_empty_for_test();
        if (with_cs_work) {
            // Touched delta root — commit_cs_has_work() true (mutated face).
            auto& cs = tc->constraint_system();
            const auto v = cs.fresh_var();
            cs.mark_touched_on_delta(v, /*occurrence_narrow=*/false);
        }
        commit_cs_live_ = true;
    } catch (...) {
        // [SILENCE-PRIM] test helper
    }
}
void Evaluator::refresh_occurrence_on_guard_exit(std::size_t mutation_log_begin,
                                                 std::uint64_t nodes_changed) noexcept {
    // Issue #2144: never throw into Guard dtor.
    try {
        auto* m = compiler_metrics_ ? static_cast<CompilerMetrics*>(compiler_metrics_) : nullptr;
        if (m)
            m->guard_exit_occurrence_refresh_wired.store(1, std::memory_order_relaxed);
        if (!workspace_flat_ || !workspace_pool_) {
            if (m)
                m->guard_exit_occurrence_early_skip_total.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        auto& flat = *workspace_flat_;
        auto& pool = *workspace_pool_;
        // ── Collect dirty var names + occurrence-dirty If nodes ──
        std::unordered_set<std::string> dirty_var_names;
        std::vector<aura::ast::NodeId> occurrence_targets;
        std::unordered_set<aura::ast::NodeId> occurrence_seen;
        constexpr auto kOcc =
            static_cast<std::uint8_t>(aura::ast::FlatAST::DirtyReason::kOccurrenceDirty);
        auto note_var = [&](std::string_view nm) {
            if (!nm.empty())
                dirty_var_names.insert(std::string(nm));
        };
        auto collect_if_dirty = [&](aura::ast::NodeId root) {
            if (root == aura::ast::NULL_NODE || root >= flat.size())
                return;
            std::vector<aura::ast::NodeId> stack{root};
            std::vector<std::uint8_t> visited(flat.size(), 0);
            visited[static_cast<std::size_t>(root)] = 1;
            int hops = 0;
            while (!stack.empty() && hops < ::aura::scale::kTwoHundredFiftySix) {
                ++hops;
                const auto id = stack.back();
                stack.pop_back();
                auto v = flat.get(id);
                if (v.tag == aura::ast::NodeTag::IfExpr) {
                    // Ensure reanalyze can see this if after structural mutate.
                    if (!flat.is_dirty_for(id, kOcc) && flat.is_occurrence_stale(id) == 0)
                        flat.mark_dirty(id, kOcc);
                    if (occurrence_seen.insert(id).second)
                        occurrence_targets.push_back(id);
                }
                if (v.tag == aura::ast::NodeTag::Variable && v.sym_id != aura::ast::INVALID_SYM)
                    note_var(pool.resolve(v.sym_id));
                if ((v.tag == aura::ast::NodeTag::Define || v.tag == aura::ast::NodeTag::Let ||
                     v.tag == aura::ast::NodeTag::LetRec) &&
                    v.sym_id != aura::ast::INVALID_SYM)
                    note_var(pool.resolve(v.sym_id));
                for (auto c : v.children) {
                    if (c == aura::ast::NULL_NODE || c >= flat.size())
                        continue;
                    if (visited[static_cast<std::size_t>(c)])
                        continue;
                    visited[static_cast<std::size_t>(c)] = 1;
                    stack.push_back(c);
                }
            }
        };
        // Also scan any already-stale Ifs workspace-wide (bounded sample).
        auto collect_existing_stale = [&]() {
            const std::size_t n = flat.size();
            const std::size_t cap = n < ::aura::scale::kFourK ? n : ::aura::scale::kFourK;
            for (aura::ast::NodeId id = 0; id < cap; ++id) {
                if (flat.get(id).tag != aura::ast::NodeTag::IfExpr)
                    continue;
                if (flat.is_dirty_for(id, kOcc) || flat.is_occurrence_stale(id) != 0) {
                    if (occurrence_seen.insert(id).second)
                        occurrence_targets.push_back(id);
                }
            }
        };
        const auto& log = flat.all_mutations();
        if (mutation_log_begin < log.size()) {
            for (std::size_t i = mutation_log_begin; i < log.size(); ++i) {
                const auto& rec = log[i];
                if (rec.target_node != aura::ast::NULL_NODE)
                    collect_if_dirty(rec.target_node);
                if (rec.parent_id != aura::ast::NULL_NODE)
                    collect_if_dirty(rec.parent_id);
            }
        }
        // Names staged by precise mutates (defuse set).
        for (const auto& n : defuse_affected_syms_)
            note_var(n);
        // Always fold leftover stale Ifs (old bodies after rebind, ghost
        // arena nodes). Gating on nodes_changed==0 skipped them on the
        // mutate:rebind path so reanalyze could bump while stale_ifs>0.
        collect_existing_stale();
        // AC4: happy-path mutate without if-predicates / dirty names does
        // not pay reanalyze. Selective invalidate alone only runs when a
        // prior Guard exit already built a memo (engine non-null).
        if (occurrence_targets.empty() &&
            (dirty_var_names.empty() || guard_infer_engine_opaque_ == nullptr)) {
            if (m)
                m->guard_exit_occurrence_early_skip_total.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        // ── Ensure long-lived InferenceEngine (memo survives rounds) ──
        void* reg_raw = ensure_type_registry();
        if (!reg_raw) {
            if (m)
                m->guard_exit_occurrence_early_skip_total.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        auto* reg = static_cast<aura::core::TypeRegistry*>(reg_raw);
        const auto reg_gen = type_registry_generation();
        if (guard_infer_engine_opaque_ && guard_infer_registry_gen_ != reg_gen)
            destroy_guard_infer_engine();
        if (!guard_infer_engine_opaque_) {
            auto diag = std::make_unique<aura::diag::DiagnosticCollector>();
            auto eng = std::make_unique<InferenceEngine>(*reg, *diag);
            guard_infer_diag_opaque_ = aura::core::adopt_opaque(std::move(diag));
            guard_infer_engine_opaque_ = aura::core::adopt_opaque(std::move(eng));
            guard_infer_registry_gen_ = reg_gen;
        }
        auto* eng = static_cast<InferenceEngine*>(guard_infer_engine_opaque_.get());
        // Issue #4397: occurrence reanalysis uses this engine, not TypeChecker.
        eng->set_registered_prim_probe(&prim_name_registered, &primitives_);
        eng->set_cache_epoch(current_cache_epoch());
        if (compiler_metrics_) {
            // ConstraintSystem metrics pointer (narrowing_dirty_recovery etc.)
            // InferenceEngine doesn't expose set_metrics directly on all paths;
            // reanalyze bumps stats_ / narrowing_dirty_recovery_ on the engine.
        }
        eng->set_narrowing_observability_hooks([this]() { bump_narrowing_refresh_count(); },
                                               [this]() { bump_selective_recheck_count(); });
        // ── Selective memo invalidate (preserve unrelated entries) ──
        const auto dropped_vars = eng->invalidate_predicate_memo_for_var_names(dirty_var_names);
        const auto epoch = current_cache_epoch();
        const auto dropped_gen = eng->invalidate_predicate_memo_for_min_gen(epoch > 0 ? epoch : 0);
        const auto selective_n = dropped_vars + dropped_gen;
        // Issue #2285 Phase 2: selective invalidate from occurrence_targets
        // (broader than dirty_var_names which only walks the target_node
        // subtree). Covers type_dep additions and any If-context that the
        // reanalysis surfaced but the dirty walk missed. Zero cost when
        // occurrence_targets is empty (helper no-op on empty set).
        std::size_t dropped_affected = 0;
        {
            std::unordered_set<std::string> guard_affected_names;
            guard_affected_names.reserve(occurrence_targets.size());
            for (auto nid : occurrence_targets) {
                if (nid == aura::ast::NULL_NODE || nid >= flat.size())
                    continue;
                auto nv = flat.get(nid);
                if (nv.sym_id != aura::ast::INVALID_SYM &&
                    (nv.tag == aura::ast::NodeTag::Variable ||
                     nv.tag == aura::ast::NodeTag::Define || nv.tag == aura::ast::NodeTag::Let ||
                     nv.tag == aura::ast::NodeTag::LetRec ||
                     nv.tag == aura::ast::NodeTag::Lambda)) {
                    auto nm = pool.resolve(nv.sym_id);
                    if (!nm.empty())
                        guard_affected_names.insert(std::string(nm));
                }
            }
            if (!guard_affected_names.empty())
                dropped_affected =
                    eng->invalidate_predicate_memo_for_var_names(guard_affected_names);
        }
        // ── Reanalyze dirty if-contexts; clear kOccurrenceDirty / stale ──
        std::size_t refreshed = 0;
        if (!occurrence_targets.empty()) {
            refreshed = eng->reanalyze_occurrence_contexts(flat, pool, occurrence_targets);
            // Expand uses for partial recheck bookkeeping (no full infer here).
            std::vector<aura::ast::NodeId> affected = occurrence_targets;
            eng->propagate_narrowing_to_uses(flat, pool, affected);
            (void)affected;
        }
        // ── Metrics ──
        if (m) {
            m->guard_exit_occurrence_refresh_total.fetch_add(1, std::memory_order_relaxed);
            if (selective_n > 0) {
                m->guard_exit_selective_invalidate_total.fetch_add(selective_n,
                                                                   std::memory_order_relaxed);
                m->predicate_memo_selective_invalidate_total.fetch_add(selective_n,
                                                                       std::memory_order_relaxed);
                m->predicate_memo_boundary_selective_total.fetch_add(selective_n,
                                                                     std::memory_order_relaxed);
            }
            if (dropped_affected > 0) {
                // Issue #2285 Phase 2: Phase-2-only drops (occurrence_targets
                // names not already in dirty_var_names).
                m->guard_exit_selective_invalidate_total.fetch_add(dropped_affected,
                                                                   std::memory_order_relaxed);
                m->predicate_memo_selective_invalidate_total.fetch_add(dropped_affected,
                                                                       std::memory_order_relaxed);
                m->predicate_memo_boundary_selective_total.fetch_add(dropped_affected,
                                                                     std::memory_order_relaxed);
            }
            if (refreshed > 0) {
                m->guard_exit_occurrence_reanalyze_total.fetch_add(refreshed,
                                                                   std::memory_order_relaxed);
                // reanalyze bumps engine stats once per refreshed if; use
                // `refreshed` (delta), not the engine lifetime total.
                m->narrowing_dirty_recovery_total.fetch_add(refreshed, std::memory_order_relaxed);
            }
            m->predicate_memo_boundary_selective_wired.store(1, std::memory_order_relaxed);
        }
        // Linear ∩ occurrence dirty observability (#747 counters ready).
        if (refreshed > 0 || !occurrence_targets.empty())
            linear_occurrence_mutate::record_linear_occurrence_dirty();
        if (refreshed > 0)
            linear_occurrence_mutate::record_revalidate_hit();
        (void)nodes_changed;
    } catch (...) {
        // [SILENCE-PRIM-#1769] Guard dtor must never throw.
        if (auto* m =
                compiler_metrics_ ? static_cast<CompilerMetrics*>(compiler_metrics_) : nullptr)
            m->guard_exit_occurrence_early_skip_total.fetch_add(1, std::memory_order_relaxed);
    }
}
} // namespace aura::compiler
