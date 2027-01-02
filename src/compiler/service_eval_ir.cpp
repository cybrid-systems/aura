// service_eval_ir.cpp — CompilerService::eval_ir moved out of the module
// interface (#5242). Move-only: the body is unchanged.
module;
#include "compiler/user_arity.hh"
#include "core/workspace_epoch.hh" // current_mutation_epoch
#include "core/transparent_string_hash.hh"
#include "core/runtime_config.hh"
module aura.compiler.service;
import std;
namespace aura::compiler {
// Issue #5551: top-level instructions carry a source node id, but only
// lambda bodies capture node_locs. --emit-c reads that table for
// file:line:col. Fill the entry bridge from the live flat; do not install
// a callable flat on __top__.
void collect_emit_c_var_names(const aura::ast::FlatAST* flat, const aura::ast::StringPool* pool,
                              std::unordered_map<std::uint32_t, std::string>& out) {
    out.clear();
    if (flat == nullptr || pool == nullptr)
        return;
    for (aura::ast::NodeId id = 0; id < flat->size(); ++id) {
        const auto node = flat->get(id);
        if (node.tag != aura::ast::NodeTag::Variable)
            continue;
        const auto name = pool->resolve(node.sym_id);
        if (!name.empty())
            out.emplace(static_cast<std::uint32_t>(id), std::string(name));
    }
}
// Issue #5680: top-level define names (value and function defines), so the
// AOT coverage walk can tell a user binding from a primitive family prefix.
void collect_emit_c_defined_names(
    const aura::ast::FlatAST* flat, const aura::ast::StringPool* pool,
    std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>& out) {
    out.clear();
    if (flat == nullptr || pool == nullptr)
        return;
    for (aura::ast::NodeId id = 0; id < flat->size(); ++id) {
        const auto node = flat->get(id);
        if (node.tag != aura::ast::NodeTag::Define)
            continue;
        const auto name = pool->resolve(node.sym_id);
        if (!name.empty())
            out.insert(std::string(name));
    }
}
void stamp_entry_node_locs(aura::ir::IRModule& mod, const aura::ast::FlatAST* flat) {
    if (flat == nullptr || mod.functions.empty())
        return;
    const auto top = mod.entry_function_id < mod.functions.size() ? mod.entry_function_id : 0u;
    if (mod.closure_bridge.size() < mod.functions.size())
        mod.closure_bridge.resize(mod.functions.size());
    auto& locs = mod.closure_bridge[top].node_locs;
    if (!locs.empty())
        return;
    locs.reserve(flat->size());
    for (aura::ast::NodeId id = 0; id < flat->size(); ++id) {
        const auto node = flat->get(id);
        if (node.line == 0)
            continue;
        locs.push_back(aura::ir::ClosureBridgeData::NodeLoc{
            static_cast<std::uint32_t>(id), node.line, node.col == 0 ? 1u : node.col});
    }
}
[[nodiscard]] EvalResult CompilerService::eval_ir(std::string_view input) {
    // Issue #411: snapshot mutation_log_ size at entry so the
    // post-eval auto-incremental typecheck can detect new
    // mutations. See eval() above for the full pattern.
    cs_eval_mutation_log_size_at_entry_ = 0;
    if (auto* ws = evaluator_.workspace_flat())
        cs_eval_mutation_log_size_at_entry_ = ws->all_mutations().size();
    // Issue #411: RAII guard. See eval() above.
    PostEvalAutoInvokeGuard post_eval_guard(this, cs_eval_mutation_log_size_at_entry_);
    emit_c_var_names_.clear();
    // Phase 4: parse directly into FlatAST (bypasses Expr* entirely)
    // Arena-allocate FlatAST/Pool so closures can reference them across calls.
    auto alloc = arena_.allocator();
    aura::ast::StringPool* pool_ptr = nullptr;
    aura::ast::FlatAST* flat_ptr = nullptr;
    // Issue #4070: EXEMPT — stack void** dies before the next Moving rewrite.
    pool_ptr = arena_.create_with_cover<aura::ast::StringPool>(nullptr,
                                                               "stack-cover-dies-at-return", alloc);
    flat_ptr =
        arena_.create_with_cover<aura::ast::FlatAST>(nullptr, "stack-cover-dies-at-return", alloc);
    if (!pool_ptr || !flat_ptr) {
        return std::unexpected(aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError,
                                                      "eval_ir: arena allocate failed"});
    }
    auto pr = aura::parser::parse_to_flat(input, *flat_ptr, *pool_ptr);
    if (!pr.success || pr.root == aura::ast::NULL_NODE) {
        return std::unexpected(parse_error_diag(pr));
    }
    flat_ptr->root = pr.root;
    // Store for mutation targeting
    current_ast_ = flat_ptr;
    current_pool_ = pool_ptr;
    // Dual-workspace (Phase 1): propagate to Evaluator.
    evaluator_.set_flat_pool(flat_ptr, pool_ptr);
    evaluator_.set_current_flat(flat_ptr);
    evaluator_.set_current_pool(pool_ptr);
    // IR pipeline doesn't support macros — fall back to tree-walker evaluator.
    // Issue #4390: preserved / defmacro / eval_data_as_code on that walk
    // consult MacroSelfEvo before expanding. This fallback stays.
    //
    // Issue #4857: do not hand the WHOLE flat to the walker just because it
    // contains a MacroDef. The walker expands a macro call every time the
    // call is evaluated, and every hygienic expansion appends nodes and
    // restamps the flat, so one textual macro call in a hot loop grows
    // super-linearly. Run the static pass first: it expands hygienic /
    // preserved macros once and leaves legacy defmacro call sites to the
    // walker (procedural expansion must stay at runtime).
    bool has_macro_def = false;
    bool has_legacy_macro = false;
    bool has_static_macro = false;
    for (aura::ast::NodeId id = 0; id < flat_ptr->size(); ++id) {
        const auto& node = flat_ptr->get(id);
        if (node.tag != aura::ast::NodeTag::MacroDef)
            continue;
        has_macro_def = true;
        if ((node.int_value & 2) == 0)
            has_legacy_macro = true;
        else
            has_static_macro = true;
    }
    if (has_macro_def) {
        aura::ast::NodeId macro_root = flat_ptr->root;
        if (!has_legacy_macro || has_static_macro) {
            macro_root = aura::compiler::macro_expand_all(*flat_ptr, *pool_ptr, macro_root);
            // Issue #4078: a refused static expansion must not be evaluated.
            // The mixed legacy arm keeps its historical walker consult.
            if (!has_legacy_macro && aura_hygiene_expand_deny_blocks_eval())
                return std::unexpected(hygiene_expand_deny_diag(flat_ptr));
        }
        // Issue #5549: --emit-c needs the expanded program as IR. The
        // walker fallback runs the macro but stores no module. Legacy
        // defmacro stays on the walker; a static expansion can be lowered.
        const char* emit_lower = std::getenv("AURA_EMIT_C_LOWER");
        const bool lower_for_emit =
            emit_lower != nullptr && emit_lower[0] == '1' && !has_legacy_macro;
        if (!lower_for_emit)
            return evaluator_.eval_flat(*flat_ptr, *pool_ptr, macro_root, evaluator_.top_env());
        flat_ptr->root = macro_root;
    }
    // Pre-expand all macros in this expression
    auto expanded_root = aura::compiler::macro_expand_all(*flat_ptr, *pool_ptr, flat_ptr->root);
    // Issue #4078: do not validate, typecheck, or lower a refused expand.
    if (aura_hygiene_expand_deny_blocks_eval())
        return std::unexpected(hygiene_expand_deny_diag(flat_ptr));
    // Pre-execute top-level require/import/use calls to fill ir_cache_
    // so cached define functions are available during lowering.
    // Issue #123: capture the (possibly stripped) root.
    pre_exec_kept_failed_require_ = false;
    expanded_root = pre_exec_requires(*flat_ptr, *pool_ptr, expanded_root);
    // Issue #4575: same replay as eval(). A denied require is not void.
    // Issue #4918: a require that failed to RESOLVE is kept too but not
    // stashed (#4817 re-runs it in program order); IR lowering would
    // ConstVoid it, so a missing module was silent with rc=0. File mode
    // replays it on the walker as well.
    if (evaluator_.has_pending_require_diag() ||
        (pre_exec_kept_failed_require_ && evaluator_.require_failure_is_diagnostic())) {
        auto result =
            evaluator_.eval_flat(*flat_ptr, *pool_ptr, expanded_root, evaluator_.top_env());
        if (auto leftover = evaluator_.take_pending_require_diag()) {
            if (result)
                return std::unexpected(std::move(*leftover));
        }
        return result;
    }
    if (expanded_root == aura::ast::NULL_NODE) {
        return EvalResult(types::make_void());
    }
    // Issue #5766: a call to a macro a required module registered, or a
    // (load ...) that can register more at run time, is expanded by the
    // walker; lowering would compile the macro call as a call to a value
    // (#5195, the same arm as eval()).
    if (calls_walker_only_macro(*flat_ptr, *pool_ptr, expanded_root, /*with_load=*/true))
        return evaluator_.eval_flat(*flat_ptr, *pool_ptr, expanded_root, evaluator_.top_env());
    // Update root to expanded version
    flat_ptr->root = expanded_root;
    // Compile-time AST validation
    validate_ast(*flat_ptr, *pool_ptr, flat_ptr->root);
    // Pre-evaluate define-type forms to register constructor primitives
    // before IR lowering, so constructor calls in the code are resolvable.
    for (aura::ast::NodeId nid = 0; nid < flat_ptr->size(); ++nid) {
        if (flat_ptr->get(nid).tag == aura::ast::NodeTag::DefineType) {
            (void)evaluator_.eval_flat(*flat_ptr, *pool_ptr, nid, evaluator_.top_env());
        }
    }
    // Re-register ADT constructors from define-types for match exhaustiveness
    register_adt_from_define_types(*flat_ptr, *pool_ptr, flat_ptr->root);
    // Issue #73: run typecheck before lowering so the FlatAST's
    // type_id column is populated. Without this, the IR-direct
    // path (eval_ir) reads 0 from flat.type_id() and the IR's
    // type_id field is never set — which means type-driven
    // optimizations (TypeSpecializationWrap), the runtime type
    // check (IRInterpreter), and --inspect ir all see no types.
    // Compare to eval() (line ~661) which does this already.
    {
        aura::compiler::TypeCheckWrap tc_pass;
        aura::diag::DiagnosticCollector diags;
        tc_pass.set_bidirectional_mode(bidirectional_mode_);
        tc_pass.set_gradual_permissiveness(gradual_permissiveness_);
        tc_pass.check_before_lowering(*flat_ptr, *pool_ptr, flat_ptr->root, type_registry_, diags,
                                      aura::core::current_mutation_epoch(), &metrics_);
        bool has_type_error = false;
        for (auto& d : diags.diagnostics()) {
            if (d.kind == aura::diag::ErrorKind::TypeError) {
                std::println(std::cerr, "type warning (eval_ir): {}", d.format());
                has_type_error = true;
            }
        }
        if (strict_mode_ && has_type_error) {
            return std::unexpected(aura::diag::Diagnostic{aura::diag::ErrorKind::TypeError,
                                                          "type error (strict mode, eval_ir)"});
        }
    }
    // Issue #1506: partial re-lower dirty defines before define/call
    // paths (parity with eval() + eval-current).
    (void)relower_dirty_defines_from_workspace();
    // Issue #5551: --emit-c must lower a lone define into the module.
    // The cache path returns before last_ir_mod_ is stored, so an uncalled
    // (define (f) (nosuch 1)) had no IR and no located unbound.
    const char* emit_lower = std::getenv("AURA_EMIT_C_LOWER");
    const bool emit_c = emit_lower != nullptr && std::string_view(emit_lower) == "1";
    // === Phase 1: Define separation (IR caching) ===
    auto def = try_extract_define(*flat_ptr, *pool_ptr, flat_ptr->root);
    if (def && !emit_c) {
        auto& [name, _body_id] = *def;
        // Issue #1506 / #1623: prefer partial re-lower (eval_ir path).
        auto result = cache_define_prefer_partial(input, *flat_ptr, *pool_ptr, flat_ptr->root,
                                                  std::string(name), /*bind_in_env=*/true,
                                                  "__repl__", /*from_eval_ir=*/true);
        if (!result)
            return result;
        return EvalResult(types::make_void());
    }
    // Issue #2732: top-level Call to a named cached define — apply via
    // the env / ir_define closure (same path as let/apply) instead of
    // re-embedding the define IR into a fresh __top__ module. Nested
    // sibling calls re-embedded via MakeClosure remap can infinite-loop
    // on multi-define cross-call (h → g).
    if (!emit_c) {
        if (auto applied = try_dispatch_toplevel_define_call_(*flat_ptr, *pool_ptr, expanded_root))
            return *applied;
    }
    // === Normal IR path (with cache awareness) ===
    auto cache_ptr_local = ir_cache_any_empty_() ? nullptr : &ir_cache_;
    auto cache_strings_ptr = ir_cache_strings_.empty() ? nullptr : &ir_cache_strings_;
    auto ir_mod = lower_to_ir_with_cache_tracked(
        *flat_ptr, *pool_ptr, arena_, cache_ptr_local, nullptr, &evaluator_.primitives(), nullptr,
        cache_strings_ptr, nullptr, &type_registry_, value_cells_for_lowering());
    TypeSpecializationWrap ts(&type_registry_);
    TypePropagationPass tprop(&type_registry_);
    ComputeKindWrap ck;
    ArityWrap ar;
    ConstantFoldingWrap cf;
    // Issue #1418: DeadCoercionEliminationPass was wired on the
    // default eval() path but missing from eval_ir's run_pipeline
    // pack — dead CastOps accumulated on --inspect / IR-direct.
    // Issue #1457: TypePropagation before DCE for CastOp elision.
    DeadCoercionEliminationPass dce(&type_registry_);
    const std::uint64_t pipeline_epoch = aura::core::current_mutation_epoch();
    ts.set_pipeline_epoch(pipeline_epoch);
    tprop.set_pipeline_epoch(pipeline_epoch);
    ar.set_pipeline_epoch(pipeline_epoch);
    cf.set_pipeline_epoch(pipeline_epoch);
    dce.set_pipeline_epoch(pipeline_epoch);
    // Issue #5235: diagnostic output is the user's; the pass-pipeline
    // trace stays behind an explicit debug switch.
    if (const char* trace = ::aura::config::raw(::aura::config::Key::AURA_IR_PIPELINE_TRACE);
        trace != nullptr && *trace != '\0' && std::string_view(trace) != "0") {
        std::println(std::cerr, "PM: running {}->{}->{}->{}->{}->{}", ts.name(), tprop.name(),
                     ck.name(), ar.name(), cf.name(), dce.name());
    }
    // Issue #163: use run_pipeline (Pass concept fold) instead of
    // individual *.run() calls. Short-circuits on has_error().
    // Issue #1418: include DCE after ConstantFolding.
    // Issue #1457: type-propagation between TypeSpec and DCE.
    // Issue #3329: production purity / SoA / DirtyPropagator gate.
    // Issue #4007: first-eval interpreter still folds AoS IRModule
    // (SoA-only skip of dual-emit leaves no live IRModuleV2 here).
    // Named production factory is the V2 PureWrap pack; incremental
    // consume is run_production_soa_dirty_hot_pack. Do not call the
    // AoS named factory from this TU.
    aura::compiler::run_production_pipeline(ir_mod, ts, tprop, ck, ar, cf, dce);
    accumulate_type_propagation_metrics(tprop);
    accumulate_coercion_pass_metrics(ts, dce);
    if (ar.has_error()) {
        for (auto& d : ar.result().diagnostics) {
            std::println(std::cerr, "arith: {}", d.message);
        }
        return std::unexpected(
            aura::diag::Diagnostic{aura::diag::ErrorKind::ArityMismatch, "arity check failed"});
    }
    // Issue #253: accumulate linear-move elision count.
    if (ts.linear_elide_count() > 0) {
        metrics_.linear_elide_count.fetch_add(ts.linear_elide_count(), std::memory_order_relaxed);
    }
    if (cf.folded_count() > 0) {
        // Debug print removed (#63723): was polluting
        // test framework stream redirect for tests like
        // edsl-ir-cache:cascade-after-mutate. The folded
        // count is already in metrics_ via cf_pass metrics.
    }
    // ── Issue #5571: inline + closure elimination ─────────
    // Runs after the pure pass pack, before escape analysis, so both the
    // JIT and AOT-C consume the same transformed IR. AURA_INLINE=0 and
    // AURA_CLOSURE_ELIM=0 are the differential switches.
    {
        const char* inline_env = std::getenv("AURA_INLINE");
        const char* closure_env = std::getenv("AURA_CLOSURE_ELIM");
        const bool inline_on = !(inline_env != nullptr && inline_env[0] == '0');
        const bool closure_on = !(closure_env != nullptr && closure_env[0] == '0');
        if (inline_on) {
            aura::compiler::InlinePass inl;
            inl.set_respect_macro_hygiene(evaluator_.get_inline_respect_macro_hygiene());
            inl.set_enable_closure_elimination(closure_on);
            inl.run(ir_mod);
        }
    }
    // ── Run escape analysis pass (#5735 3-tier) ────────
    EscapeAnalysisWrap escape_pass;
    escape_pass.set_primitives(&evaluator_.primitives());
    escape_pass.run(ir_mod);
    // Issue #5551: --emit-c only needs the module. Executing it would run
    // effects (write-file creates the target) and mix display into the
    // emit stdout. Other eval_ir callers do not set this variable.
    if (emit_c) {
        // Issue #5569: the AOT-C emitter reads the slot type/tag columns.
        // The production pipeline can skip a function's AoS run when the
        // dirty mask is empty, so materialize both columns before emit.
        for (auto& func : ir_mod.functions) {
            if (func.slot_types.size() != func.local_count ||
                func.slot_type_tags.size() != func.local_count)
                aura::compiler::compute_slot_types(func, &type_registry_);
        }
        stamp_entry_node_locs(ir_mod, flat_ptr);
        collect_emit_c_var_names(flat_ptr, pool_ptr, emit_c_var_names_);
        collect_emit_c_defined_names(flat_ptr, pool_ptr, emit_c_defined_names_);
    }
    last_ir_mod_ = ir_mod;
    auto ir_mod_ptr = last_ir_mod_;
    const auto& live_ir_mod = *ir_mod_ptr; // Issue #4936: engaged just above
    last_ir_stats_ = aura::ir::compute_ir_stats(live_ir_mod);
    last_escape_maps_ = escape_pass.take_maps();
    last_escape_summaries_ = escape_pass.take_summaries();
    // Issue #2100: accumulate MacroIntroduced IR attrs for deopt restore.
    note_macro_ir_attrs_from_module(live_ir_mod);
    if (emit_c)
        return EvalResult(types::make_void());
    aura::compiler::IRContext ctx(evaluator_.primitives(), &type_registry_, &metrics_, &evaluator_);
    auto ir_interp = std::make_shared<aura::compiler::IRInterpreter>(live_ir_mod, ctx);
    seed_eval_interp_closure_cursor(*ir_interp);
    ir_interp->set_strategy(strategy_);
    if (!last_escape_maps_.empty())
        ir_interp->set_escape_maps(last_escape_maps_);
    if (!last_escape_summaries_.empty())
        ir_interp->set_escape_summaries(last_escape_summaries_);
    if (strict_mode_)
        ir_interp->set_strict_mode(true);
    // Set IR closure bridge — enables tree-walker primitives (map/filter/foldl)
    // to call IR-produced closures.
    auto prev_bridge = evaluator_.closure_bridge();
    const auto owner_tid = std::this_thread::get_id();
    evaluator_.set_closure_bridge(
        [this, ir_interp, ir_mod_ptr,
         owner_tid](aura::compiler::ClosureId cid,
                    std::span<const types::EvalValue> args) -> std::optional<types::EvalValue> {
            // The temporary bridge owns an IRInterpreter that only its
            // installing thread may execute/inspect. A sibling fiber (the
            // concurrent-rebind caller) must resolve through the global
            // define/retired-id dispatch instead of racing runtime_closures_.
            if (std::this_thread::get_id() != owner_tid) {
                if (auto ir_define = dispatch_ir_define_closure(cid, args))
                    return ir_define;
                // IR runtime closures minted by this temporary interpreter
                // (e.g. parallel-intend thunks or fiber callbacks) are not in
                // the define registry; only those may inspect this interpreter.
                if (!ir_interp->owns_runtime_closure_any_thread(cid))
                    return std::optional<types::EvalValue>{};
            }
            auto snap = ir_interp->inspect_closure(cid);
            if (!snap) {
                // Issue #5499: a define's publication (or its retired
                // generation) is owned by ANOTHER binding / the persistent
                // define registry, not by this module's interpreter, so a
                // local inspect miss used to deny the call outright. That is
                // the same cross-binding fallback the sibling bridge in
                // service_eval.cpp already takes (#4715); without it a
                // top-level (map f ...) over an imported define returned ()
                // for every element.
                if (auto ir_define = dispatch_ir_define_closure(cid, args))
                    return ir_define;
                return std::nullopt;
            }
            // Issue #6276: cached function copies carry no body flat (their
            // body_id belongs to the cached define's own FlatAST). Run them
            // through the owning interpreter instead of reparsing stale
            // source or reading a foreign node.
            if (snap->func_id < ir_mod_ptr->closure_bridge.size()) {
                const auto& cached_bridge = ir_mod_ptr->closure_bridge[snap->func_id];
                if (!cached_bridge.flat && !cached_bridge.pool &&
                    cached_bridge.body_id == aura::ast::NULL_NODE &&
                    cached_bridge.body_source.empty()) {
                    if (auto ir_call = ir_interp->call_closure(cid, args))
                        return *ir_call;
                    return std::nullopt;
                }
            }
            // Bridge Env must inherit `owner_` from top_env so primitive
            // dispatch (which calls eval_env.owner()->bump_primitive_call_count)
            // can find the CompilerMetrics via the SoA walk. Default-constructing
            // `Env ne` leaves owner_=nullptr → SIGSEGV (si_addr=0x528, vtable
            // slot offset) on the first primitive call inside an IR bridge,
            // e.g. `(map (lambda (x) (+ x 1)) (list 1 2 3))`. Mirrors
            // dispatch_ir_define_closure's pattern at the cached-define site.
            aura::compiler::Env ne(&evaluator_.top_env());
            ne.set_primitives(&evaluator_.primitives());
            // Free variables captured from an enclosing IR frame are cell
            // references from the IR interpreter's cell_heap_. The tree-walker
            // Env cannot dereference an IR cell id (its cells_ are a different
            // heap), so a callback passed to map/for-each/filter read a
            // captured global as void. Resolve the IR cells to their values
            // before binding the bridge Env.
            auto bridge_value = [&](types::EvalValue v) {
                if (!types::is_cell(v))
                    return v;
                if (auto cell = ir_interp->inspect_cell(types::as_cell_id(v)))
                    return *cell;
                return v;
            };
            for (std::size_t i = 0; i < snap->env.size() && i < snap->func_free_vars.size(); ++i)
                ne.bind(snap->func_free_vars[i], bridge_value(snap->env[i]));
            // A tree-walker caller (a required module, map/filter) reaches an
            // IR closure through this bridge. Binding by position dropped
            // extra arguments and left missing ones unbound, so the call ran
            // instead of raising the arity mismatch the direct face raises.
            // Apply the same user-arity gate as the IR interpreter, and pack
            // a dotted rest parameter into a list.
            if (snap->func_id < ir_mod_ptr->functions.size()) {
                const auto& bf = ir_mod_ptr->functions[snap->func_id];
                if (user_arity_mismatch(static_cast<std::size_t>(bf.arg_count), bf.variadic,
                                        args.size())) {
                    set_pending_user_arity(
                        user_arity_message(snap->func_name, static_cast<std::size_t>(bf.arg_count),
                                           bf.variadic, args.size()));
                    return std::nullopt;
                }
                if (bf.variadic && !snap->func_params.empty()) {
                    const std::size_t named = snap->func_params.size() - 1;
                    for (std::size_t i = 0; i < named && i < args.size(); ++i)
                        ne.bind(snap->func_params[i], args[i]);
                    types::EvalValue rest = types::make_void();
                    for (std::size_t i = args.size(); i > named; --i) {
                        const auto pid = evaluator_.mint_pair(args[i - 1], rest,
                                                              /*check_quota=*/false);
                        rest = types::make_pair(pid);
                    }
                    ne.bind(snap->func_params[named], rest);
                } else {
                    for (std::size_t i = 0; i < snap->func_params.size() && i < args.size(); ++i)
                        ne.bind(snap->func_params[i], args[i]);
                }
            } else {
                for (std::size_t i = 0; i < snap->func_params.size() && i < args.size(); ++i)
                    ne.bind(snap->func_params[i], args[i]);
            }
            // Issue #5788: those binds are pool-less, so only the string
            // array is filled. A lambda evaluated in this body captures
            // that env. materialize_call_env treats the length mismatch
            // as a hard dual-path desync and returns an empty env, so a
            // fiber applying the thunk (a map callback passed to
            // fiber:spawn) reports the first free name unbound. A
            // same-thread call fails this eval_flat and falls through to
            // call_closure, which hides the hole. Stamp the body pool
            // before eval_flat: set_pool rekeys the string rows into that
            // pool's SymIds and the capture stays consistent.
            auto arm_bridge_pool = [&ne](const aura::ast::StringPool* pool) {
                if (pool != nullptr)
                    ne.set_pool(pool);
            };
            // Try bridge data from IR module. Issue #224 Cycle 2:
            // shared_ptr is a non-owning view; dereference via .get()
            // and const_cast (eval_flat's signature takes non-const
            // refs but doesn't actually mutate the FlatAST).
            if (snap->func_id < ir_mod_ptr->closure_bridge.size()) {
                auto& bd = ir_mod_ptr->closure_bridge[snap->func_id];
                if (bd.flat && bd.pool) {
                    arm_bridge_pool(bd.pool.get()); // Issue #5788
                    auto r = evaluator_.eval_flat(*const_cast<ast::FlatAST*>(bd.flat.get()),
                                                  *const_cast<ast::StringPool*>(bd.pool.get()),
                                                  bd.body_id, ne);
                    if (r)
                        return *r;
                }
                if (!bd.body_source.empty()) {
                    auto fallback_alloc = arena_.allocator();
                    aura::ast::StringPool* f_pool = nullptr;
                    aura::ast::FlatAST* f_flat = nullptr;
                    // Issue #4070: EXEMPT — stack void** dies before the next Moving rewrite.
                    f_pool = arena_.create_with_cover<aura::ast::StringPool>(
                        nullptr, "stack-cover-dies-at-return", fallback_alloc);
                    f_flat = arena_.create_with_cover<aura::ast::FlatAST>(
                        nullptr, "stack-cover-dies-at-return", fallback_alloc);
                    if (!f_pool || !f_flat)
                        return std::nullopt;
                    auto f_pr = aura::parser::parse_to_flat(bd.body_source, *f_flat, *f_pool);
                    if (f_pr.success && f_pr.root != aura::ast::NULL_NODE) {
                        f_flat->root = f_pr.root;
                        arm_bridge_pool(f_pool); // Issue #5788
                        auto r = evaluator_.eval_flat(*f_flat, *f_pool, f_pr.root, ne);
                        if (r)
                            return *r;
                    }
                }
            }
            // Issue #5499: a closure this module minted for a cached define
            // has no tree-walker bridge data (the body was lowered to IR, the
            // FlatAST was never attached), so eval_flat above is not an
            // option. Run it through the interpreter that owns it instead of
            // denying the call - a primitive HOF (map / filter / foldl)
            // passing an imported define back out is exactly this shape.
            // Reentrant: call_closure keeps the caller's frames (#272).
            auto ir_call = ir_interp->call_closure(cid, args);
            if (ir_call)
                return *ir_call;
            return std::nullopt;
        });
    auto result = ir_interp->execute();
    // Restore the caller's bridge when re-entered (eval-current inside a
    // running form: suite/concurrent_dual_rebind_2738's while closures
    // lost their bridge after the nested run), else the persistent one.
    if (prev_bridge)
        evaluator_.set_closure_bridge(std::move(prev_bridge));
    else
        install_persistent_define_closure_bridge();
    // Capture runtime state for --inspect
    last_closures_ = ir_interp->list_closures();
    last_cells_ = ir_interp->list_cells();
    // ── Shape profile recording (Phase 1, #53) ─────────────
    if (result) {
        record_eval_result_shape(session_id_, last_ir_mod_, ir_interp.get(), *result);
    }
    // Issue #411: post-eval auto-incremental typecheck.
    // The guard (constructed in eval_ir) fires the auto-
    // invoke on scope exit, covering ALL return paths.
    // See PostEvalAutoInvokeGuard for the full pattern.
    // Issue #4899: same statement-position conversion as eval().
    return file_mode_statement_error(std::move(result), *flat_ptr, expanded_root);
}
bool CompilerService::specialize_one_lambda_via_ir(const std::string& name) {
    IrCacheGate ir_gate(ir_cache_gate_); // #4717 shared IR/closure cache
    const std::string* source_text = function_source_(name);
    if (source_text == nullptr)
        return false;
    const std::string& source = *source_text;
    // Issue #4583: this parse dies with the function. arena_ is
    // monotonic, so one FlatAST per mutate:rebind never returned.
    std::pmr::monotonic_buffer_resource scratch;
    const auto alloc = std::pmr::polymorphic_allocator<std::byte>{&scratch};
    aura::ast::StringPool pool(alloc);
    aura::ast::FlatAST flat(alloc);
    auto pr = aura::parser::parse_to_flat(source, flat, pool);
    if (!pr.success || pr.root == aura::ast::NULL_NODE)
        return false;
    flat.root = pr.root;
    // Issue #5384: scope the parse to the NAMED define before any guard or
    // lowering. A module-text source row (a same-name module define recorded
    // by cache_module) parses to many defines; the #4621/#4618/#4372/#4587
    // gates read flat.root, so they checked the FIRST define while the
    // lowering published the named one — a rest-param define slipped past
    // the rest gate and its closure resolved to a sibling function. The
    // relower cascade already scopes this way (#2730).
    {
        const auto defs = find_top_level_defines(flat, pool, pr.root);
        for (const auto& [n, id] : defs) {
            if (n == name) {
                flat.root = id;
                break;
            }
        }
    }
    // Issue #5421: dotted-rest is lowerable; the IR interpreter packs
    // trailing user arguments into a pair list (parity with #5222 JIT).
    // Issue #4618: a body whose set! targets a non-local cannot be
    // lowered to IR - lowering_impl.cpp's Set has no store for a
    // top-level cell and returns the value with the store dropped.
    // cache_define refuses such a body (#3927); this pass re-lowered it
    // and rebound the define to the IR closure, so a set! of a
    // workspace or host global was a silent no-op after
    // (eval-current). Keep the tree-walker closure eval-current bound,
    // the same refusal shape #4372 uses for a lambda-form while.
    if (define_body_sets_nonlocal(flat, pool, flat.root, name))
        return false;
    // Issue #4372: lambda-form while applies its closures from the
    // primitive. Those ids are not this define's IR closure, so the
    // bridge never observes set! of the let cell and the call returns
    // the value from before the loop. Leave the tree-walker closure
    // that eval-current just bound.
    struct LambdaWhile {
        const aura::ast::FlatAST& f;
        const aura::ast::StringPool& p;
        bool hit = false;
        void walk(aura::ast::NodeId id) {
            if (hit || id == aura::ast::NULL_NODE || id >= f.size() || f.is_free_slot(id))
                return;
            auto nv = f.get(id);
            if (nv.tag == aura::ast::NodeTag::Quote)
                return;
            if (nv.tag == aura::ast::NodeTag::Call && nv.children.size() >= 3) {
                auto callee_id = nv.child(0);
                if (callee_id < f.size()) {
                    auto cal = f.get(callee_id);
                    if (cal.tag == aura::ast::NodeTag::Variable &&
                        p.resolve(cal.sym_id) == "while") {
                        const bool arm1 = nv.child(1) < f.size() &&
                                          f.get(nv.child(1)).tag == aura::ast::NodeTag::Lambda;
                        const bool arm2 = nv.child(2) < f.size() &&
                                          f.get(nv.child(2)).tag == aura::ast::NodeTag::Lambda;
                        if (arm1 || arm2)
                            hit = true;
                    }
                }
            }
            if (hit)
                return;
            for (auto c : nv.children)
                walk(c);
        }
    } lambda_while{flat, pool};
    lambda_while.walk(flat.root);
    if (lambda_while.hit)
        return false;
    // Issue #4587: a free name the lowerer cannot resolve becomes
    // ConstI64 0, and an Add of that 0 hides the unbound error.
    // Host cells and cached callees are real loads. Anything else
    // stays on the tree walker, which reports unbound. Checked
    // before the erase so a refused define keeps its TW cell.
    // Issue #5969: the walker/lowering consume one private snapshot of the
    // value cells (the service map is rewritten by other fibers).
    auto value_cells = tw_value_cells_snapshot();
    // Keep the IR-specialization eligibility identical to the pre-#5969
    // contract: only cells already in the IR value map/cache, never a live
    // top-env cell. Allowing a new top binding here made a redefined define
    // replace the IR binding that an older closure still points at (#4354).
    if (workspace_lambda_free_name_unresolved(flat, pool, flat.root, name, value_cells, false,
                                              &ir_cache_, NULL_ENV_ID))
        return false;
    // Value-cell rows point at the tree-walker closure from eval_flat.
    // Drop this name before lowering so a later caller copies the
    // specialised body instead of TopCellLoad of that closure.
    // Issue #4372 / #4587 keep the row when the body stays on the walker.
    ir_value_cell_bindings_.erase(name);
    value_cells.erase(name);
    auto cache_ptr = ir_cache_any_empty_() ? nullptr : &ir_cache_;
    auto cache_bridge_ptr = ir_cache_bridge_.empty() ? nullptr : &ir_cache_bridge_;
    auto cache_strings_ptr = ir_cache_strings_.empty() ? nullptr : &ir_cache_strings_;
    auto ir_mod = lower_to_ir_with_cache_tracked(
        flat, pool, arena_, cache_ptr, nullptr, &evaluator_.primitives(), cache_bridge_ptr,
        cache_strings_ptr, &name, &type_registry_, &value_cells);
    // Issue #4630: hash-cons the inlined callee copies (one copy per
    // callee instead of one per call site) so the specialised bundle
    // stays O(depth) instead of 2^depth.
    (void)hash_cons_module_functions(ir_mod);
    if (ir_mod.functions.empty())
        return false;
    std::vector<aura::ir::IRFunction> bundle;
    bundle.reserve(ir_mod.functions.size());
    std::size_t own_pos = 0;
    for (const auto& func : ir_mod.functions) {
        if (func.id == ir_mod.entry_function_id)
            continue;
        auto copy = func;
        // Same stable name cache_define uses, so a caller lower copies
        // this body instead of emitting a zero for an unknown variable.
        if (copy.name.empty() || copy.name == "__lambda__")
            copy.name = name + "#" + std::to_string(own_pos++);
        bundle.push_back(std::move(copy));
    }
    if (!bundle.empty()) {
        ir_cache_[name] = bundle;
        ir_cache_strings_[name] =
            std::make_shared<const std::vector<std::string>>(ir_mod.string_pool);
        if (auto vit = ir_cache_v2_.find(name); vit != ir_cache_v2_.end()) {
            // The interpreter just took this body. A dirty v2 row would
            // report 'full' for a let-loop even though the bind is clean.
            vit->second.irs = std::move(bundle);
            vit->second.invalidate_irs_layout_(); // Issue #4615
            vit->second.init_block_dirty_from_irs();
            vit->second.clear_all_block_dirty();
            vit->second.dirty = false;
        }
    }
    store_function_source_(name, source);
    return bind_function_define_via_ir(ir_mod, name);
}
} // namespace aura::compiler
