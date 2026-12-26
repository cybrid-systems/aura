// service_while_tier.cpp — Issue #6161: top-level / fiber while loops in the
// native tier.
//
// A hot tree-walker `while` loop is lowered as a synthetic lambda that takes
// the loop's captured bindings as leading args, runs the loop natively, and
// returns the updated captured state as a cons chain. The hook writes the
// updated values back into the live evaluator cells. Translation is pure:
// side-effecting primitives stay outside tier_snapshot's allowlist and are
// refused with a named reason.
module;
#include "core/scale_constants.hh"
#include "compiler/tier1_stencil.hh"
#include <cstdio>
module aura.compiler.service;
import std;
import aura.core.ast;
import aura.compiler.evaluator;
namespace aura::compiler {
namespace {
    constexpr std::uint32_t kWhileTierMaxCaptures = 16;
    bool while_tier_syntax_name(std::string_view n) noexcept {
        return n == "while" || n == "if" || n == "let" || n == "letrec" || n == "set!" ||
               n == "begin" || n == "define" || n == "lambda" || n == "quote" || n == "cond" ||
               n == "and" || n == "or" || n == "not" || n == "when" || n == "unless" || n == "list";
    }
    std::uint8_t while_tier_value_kind(const types::EvalValue& v) noexcept {
        if (types::is_int(v))
            return 1;
        if (types::is_float(v))
            return 2;
        if (types::is_bool(v))
            return 3;
        if (types::is_string(v))
            return 4;
        if (types::is_keyword(v))
            return 5;
        if (types::is_symbol(v))
            return 6;
        // Pair and empty list share the opaque heap-ref slot class: the loop
        // only stores/passes them unless arithmetic reads them.
        if (types::is_pair(v) || types::is_void(v))
            return 7;
        if (types::is_hash(v))
            return 8;
        if (types::is_vector(v))
            return 9;
        return 0;
    }
} // namespace
bool CompilerService::try_publish_tier1_stencil(TierJob4682& job) {
    if (!job.slot)
        return false;
    if (job.instrs.size() != job.blocks.size())
        return false;
    job.fn.name = job.name.c_str();
    job.fn.blocks = job.blocks.data();
    job.fn.num_blocks = static_cast<std::uint32_t>(job.blocks.size());
    for (std::size_t idx = 0; idx < job.blocks.size(); ++idx)
        job.blocks[idx].instructions = job.instrs[idx].data();
    const auto compiled = aura::jit::tier1::compile(job.fn);
    if (compiled.fn == nullptr)
        return false;
    if (tier_jit_trace())
        std::fprintf(stderr, "[tier1] %s stencil bytes=%u\n", job.name.c_str(),
                     static_cast<unsigned>(compiled.code_bytes));
    job.slot->local_count = job.fn.local_count;
    job.slot->arg_count = job.fn.arg_count;
    job.slot->adaptive_key = job.adaptive_key;
    const auto prev_t1 = job.slot->tier1_owned_fn.exchange(compiled.fn, std::memory_order_acq_rel);
    job.slot->tier1_stencil.store(1, std::memory_order_release);
    job.slot->fn.store(compiled.fn, std::memory_order_seq_cst);
    job.slot->tier.store(1, std::memory_order_release);
    job.slot->state.store(2, std::memory_order_release);
    if (prev_t1 != nullptr && prev_t1 != compiled.fn)
        aura::jit::tier1::release(prev_t1);
    return true;
}
int CompilerService::tw_while_hook_thunk(void* ctx, const Env* env, const void* flat,
                                         const void* pool, std::uint32_t node_id,
                                         std::uint64_t flat_generation) {
    auto* svc = static_cast<CompilerService*>(ctx);
    if (svc == nullptr || env == nullptr || flat == nullptr || pool == nullptr)
        return -1;
    return svc->tw_while_tier_try(env, flat, pool, node_id, flat_generation);
}
int CompilerService::tw_while_tier_try(const Env* env, const void* flat, const void* pool,
                                       std::uint32_t node_id, std::uint64_t flat_generation) {
    if (!tier_jit_enabled())
        return -1;
    const std::uint64_t bind_gen = evaluator_.top_bind_generation();
    if (tw_ineligible_tls_hit(flat, node_id, flat_generation, bind_gen, /*kind=*/2) ||
        tw_ineligible_global_hit(flat, node_id, flat_generation, bind_gen, /*kind=*/2))
        return -1;
    const auto refuse = [&](std::string_view why) -> int {
        if (tier_jit_trace()) {
            std::fprintf(stderr, "[tier4682] while %u ineligible: %.*s\n", node_id,
                         static_cast<int>(why.size()), why.data());
        }
        tw_ineligible_record(flat, node_id, flat_generation, bind_gen, /*kind=*/2);
        return -1;
    };
    std::shared_ptr<TierSlot4682> slot_ref;
    std::vector<std::string> names_copy;
    std::vector<std::uint8_t> mutated_copy;
    std::vector<std::uint8_t> kinds_copy;
    bool prepared_now = false;
    {
        std::unique_lock<std::mutex> while_lock(tw_while_mu);
        TwWhileKey4682 key{flat, node_id, flat_generation};
        auto it = tw_while.find(key);
        if (it == tw_while.end()) {
            if (tw_while.size() >= ::aura::scale::kFiveTwelve)
                tw_while.clear(); // bounded: one entry per hot loop body
            it = tw_while.try_emplace(key).first;
            TwWhileEntry4682& entry = it->second;
            const auto* cf = static_cast<const aura::ast::FlatAST*>(flat);
            const auto* cp = static_cast<const aura::ast::StringPool*>(pool);
            std::string while_source;
            std::vector<std::string> names;
            std::vector<std::uint8_t> mutated;
            bool shape_bad = false;
            {
                Evaluator::WorkspaceSharedLock workspace_hold(evaluator_);
                auto soa_guard = cf->try_acquire_soa_reader_lock();
                std::shared_lock<std::shared_mutex> publish_guard(cf->node_slot_publish_mutex());
                auto structural_guard = cf->try_acquire_reader_lock();
                if (node_id >= cf->size() || cf->is_free_slot(node_id)) {
                    shape_bad = true;
                } else {
                    const auto nv = cf->get(node_id);
                    const auto callee_id = nv.children.empty() ? aura::ast::NULL_NODE : nv.child(0);
                    bool is_while = false;
                    if (nv.tag == aura::ast::NodeTag::Call && nv.children.size() >= 3 &&
                        callee_id < cf->size()) {
                        const auto cal = cf->get(callee_id);
                        is_while = cal.tag == aura::ast::NodeTag::Variable &&
                                   cp->resolve(cal.sym_id) == "while";
                    }
                    if (!is_while) {
                        shape_bad = true;
                    } else {
                        while_source = aura::ast::unparse_to_string(*cf, *cp, node_id);
                        // Collect free names (reads and set! stores) outside
                        // inner lambda / let binders. Primitive / syntax
                        // names stay free for lowering to resolve; user
                        // bindings become leading lambda args.
                        std::vector<std::unordered_set<std::string>> scopes;
                        std::unordered_set<std::string> seen;
                        const auto& prims = evaluator_.primitives();
                        const auto is_bound = [&](const std::string& nm) {
                            for (auto sit = scopes.rbegin(); sit != scopes.rend(); ++sit)
                                if (sit->count(nm) != 0)
                                    return true;
                            return false;
                        };
                        const auto note_free = [&](const std::string& nm, bool is_mutated) {
                            if (nm.empty() || nm[0] == ':')
                                return;
                            if (while_tier_syntax_name(nm))
                                return;
                            if (prims.slot_for_name(nm) < prims.slot_count())
                                return;
                            const auto [sit, inserted] = seen.emplace(nm);
                            if (inserted) {
                                names.push_back(nm);
                                mutated.push_back(is_mutated ? std::uint8_t{1} : std::uint8_t{0});
                            } else if (is_mutated) {
                                for (std::size_t i = 0; i < names.size(); ++i)
                                    if (names[i] == nm)
                                        mutated[i] = 1;
                            }
                            (void)sit;
                        };
                        auto walk = [&](this auto& self, aura::ast::NodeId id) -> void {
                            if (id == aura::ast::NULL_NODE || id >= cf->size() ||
                                cf->is_free_slot(id))
                                return;
                            const auto cur = cf->get(id);
                            if (cur.tag == aura::ast::NodeTag::Quote)
                                return;
                            if (cur.tag == aura::ast::NodeTag::Lambda) {
                                scopes.emplace_back();
                                for (const auto pid : cur.params) {
                                    const auto pn = std::string(cp->resolve(pid));
                                    if (!pn.empty())
                                        scopes.back().insert(pn);
                                }
                                for (const auto c : cur.children)
                                    self(c);
                                scopes.pop_back();
                                return;
                            }
                            if (cur.tag == aura::ast::NodeTag::Let ||
                                cur.tag == aura::ast::NodeTag::LetRec) {
                                const bool rec = cur.tag == aura::ast::NodeTag::LetRec;
                                std::string nm;
                                if (cur.sym_id != aura::ast::INVALID_SYM)
                                    nm = std::string(cp->resolve(cur.sym_id));
                                if (rec && !nm.empty()) {
                                    scopes.emplace_back();
                                    scopes.back().insert(nm);
                                }
                                if (!cur.children.empty())
                                    self(cur.child(0));
                                if (!rec && !nm.empty()) {
                                    scopes.emplace_back();
                                    scopes.back().insert(nm);
                                }
                                for (std::size_t ci = 1; ci < cur.children.size(); ++ci)
                                    self(cur.child(static_cast<std::uint32_t>(ci)));
                                if (!nm.empty())
                                    scopes.pop_back();
                                return;
                            }
                            if (cur.tag == aura::ast::NodeTag::Variable) {
                                if (cur.sym_id != aura::ast::INVALID_SYM) {
                                    const std::string nm(cp->resolve(cur.sym_id));
                                    if (!is_bound(nm))
                                        note_free(nm, false);
                                }
                                return;
                            }
                            if (cur.tag == aura::ast::NodeTag::Set) {
                                if (cur.sym_id != aura::ast::INVALID_SYM) {
                                    const std::string nm(cp->resolve(cur.sym_id));
                                    if (!is_bound(nm))
                                        note_free(nm, true);
                                }
                                for (const auto c : cur.children)
                                    self(c);
                                return;
                            }
                            if (cur.tag == aura::ast::NodeTag::Define) {
                                if (cur.sym_id != aura::ast::INVALID_SYM) {
                                    scopes.emplace_back();
                                    scopes.back().insert(std::string(cp->resolve(cur.sym_id)));
                                }
                                for (const auto c : cur.children)
                                    self(c);
                                if (cur.sym_id != aura::ast::INVALID_SYM)
                                    scopes.pop_back();
                                return;
                            }
                            for (const auto c : cur.children)
                                self(c);
                        };
                        scopes.emplace_back();
                        walk(node_id);
                        scopes.pop_back();
                    }
                }
            }
            if (shape_bad || while_source.empty()) {
                entry.ineligible = true;
                return refuse("not a compilable while form");
            }
            if (names.size() > kWhileTierMaxCaptures) {
                entry.ineligible = true;
                return refuse("captured bindings exceed the loop tier limit");
            }
            // Resolve the captured bindings against the live env. Every
            // set! target must be a cell so the native state can be written
            // back through the evaluator cell heap.
            std::vector<std::uint64_t> cell_ids;
            std::vector<types::EvalValue> values;
            const auto resolve_captures = [&]() -> bool {
                values.clear();
                cell_ids.clear();
                const auto& cells = evaluator_.cells();
                for (std::size_t i = 0; i < names.size(); ++i) {
                    const auto raw = env->lookup_binding(names[i]);
                    if (!raw)
                        return false;
                    types::EvalValue v = *raw;
                    std::uint64_t ci = std::numeric_limits<std::uint64_t>::max();
                    if (types::is_cell(v)) {
                        ci = static_cast<std::uint64_t>(types::as_cell_id(v));
                        if (ci >= cells.size())
                            return false;
                        v = cells[ci];
                    }
                    if (mutated[i] != 0 && ci == std::numeric_limits<std::uint64_t>::max())
                        return false;
                    if (while_tier_value_kind(v) == 0)
                        return false;
                    values.push_back(v);
                    cell_ids.push_back(ci);
                }
                return true;
            };
            if (!resolve_captures()) {
                entry.ineligible = true;
                return refuse("captured binding is not a supported value or mutable cell");
            }
            std::string result_expr = "(quote ())";
            for (auto rit = names.rbegin(); rit != names.rend(); ++rit)
                result_expr = "(cons " + *rit + " " + result_expr + ")";
            std::string synth = "(lambda (";
            for (std::size_t i = 0; i < names.size(); ++i) {
                if (i != 0)
                    synth += ' ';
                synth += names[i];
            }
            synth += ") (begin ";
            synth += while_source;
            synth += ' ';
            synth += result_expr;
            synth += "))";
            std::scoped_lock lower_lock(tw_lower_mu);
            std::pmr::monotonic_buffer_resource scratch;
            const auto alloc = std::pmr::polymorphic_allocator<std::byte>{&scratch};
            aura::ast::StringPool scratch_pool(alloc);
            aura::ast::FlatAST scratch_flat(alloc);
            auto pr = aura::parser::parse_to_flat(synth, scratch_flat, scratch_pool);
            if (!pr.success || pr.root == aura::ast::NULL_NODE) {
                entry.ineligible = true;
                return refuse("synthetic loop lambda failed to parse");
            }
            scratch_flat.root = pr.root;
            if (define_body_sets_nonlocal(scratch_flat, scratch_pool, pr.root, "__while__")) {
                entry.ineligible = true;
                return refuse("sets a nonlocal binding");
            }
            TierValueCells4682 value_cells;
            if (workspace_lambda_free_name_unresolved(
                    scratch_flat, scratch_pool, pr.root, "__while__", value_cells,
                    /*resolve_top_values=*/false, nullptr, NULL_ENV_ID)) {
                entry.ineligible = true;
                return refuse("unresolved free name");
            }
            auto mod = [&] {
                const IrCacheGate ir_gate(ir_cache_gate_);
                return lower_to_ir_with_cache_tracked(
                    scratch_flat, scratch_pool, arena_, nullptr, nullptr, &evaluator_.primitives(),
                    nullptr, nullptr, nullptr, &type_registry_, &value_cells);
            }();
            const aura::ir::IRFunction* cand = nullptr;
            std::size_t non_entry = 0;
            for (const auto& f : mod.functions) {
                if (f.id == mod.entry_function_id)
                    continue;
                ++non_entry;
                if (f.arg_count == names.size() && f.free_vars.empty())
                    cand = &f;
            }
            if (cand == nullptr || non_entry != 1) {
                entry.ineligible = true;
                return refuse("loop body is not one pure standalone function");
            }
            entry.slot = std::make_shared<TierSlot4682>();
            constexpr std::uint32_t kNoCell = std::numeric_limits<std::uint32_t>::max();
            auto job = tier_snapshot(mod, types::make_void(), *entry.slot,
                                     "__tier6161__while" + std::to_string(node_id), kNoCell,
                                     cand->id, kNoCell, 0,
                                     /*allow_zero_self_refs=*/true);
            if (!job || entry.slot->self_cell != kNoCell || job->self_calls != 0 ||
                !entry.slot->global_cells.empty()) {
                entry.ineligible = true;
                entry.slot.reset();
                return refuse("loop body outside the native loop subset");
            }
            entry.names = std::move(names);
            entry.mutated = std::move(mutated);
            entry.arg_kinds.clear();
            entry.arg_kinds.reserve(values.size());
            for (const auto& v : values)
                entry.arg_kinds.push_back(while_tier_value_kind(v));
            // Issue #6171: while-loop OSR enters the Tier-2 O3 pipeline
            // with adaptive_state armed for precise backedge deopt.
            job->adaptive_key.tier = 2;
            auto slot = entry.slot;
            job->slot = slot;
            if (!try_publish_tier1_stencil(*job))
                slot->state.store(1, std::memory_order_release);
            tier_stats.queued.fetch_add(1, std::memory_order_relaxed);
            if (tier_jit_trace())
                std::fprintf(stderr, "[tier4682] while %u queued as %s\n", node_id,
                             job->name.c_str());
            ensure_tier_worker().enqueue(std::move(job), tier_stats);
            if (tier_jit_sync())
                tier_worker_a->drain();
            prepared_now = true;
        } else {
            TwWhileEntry4682& existing = it->second;
            if (existing.ineligible || !existing.slot ||
                existing.slot->state.load(std::memory_order_acquire) == 3) {
                if (!existing.ineligible) {
                    existing.ineligible = true;
                    (void)refuse("compile failed or retired");
                }
                return -1;
            }
        }
        TwWhileEntry4682& entry = it->second;
        slot_ref = entry.slot;
        names_copy = entry.names;
        mutated_copy = entry.mutated;
        kinds_copy = entry.arg_kinds;
    }
    if (slot_ref == nullptr)
        return -1;
    if (slot_ref->fn.load(std::memory_order_acquire) == nullptr) {
        if (prepared_now || slot_ref->state.load(std::memory_order_acquire) == 1)
            return 0; // still compiling
        return -1;
    }
    // Re-resolve the live bindings for this loop instance (fresh let cells
    // differ per closure call) and validate the argument kinds once more.
    std::vector<types::EvalValue> values;
    std::vector<std::uint64_t> cell_ids;
    {
        const auto& cells = evaluator_.cells();
        values.reserve(names_copy.size());
        cell_ids.reserve(names_copy.size());
        for (std::size_t i = 0; i < names_copy.size(); ++i) {
            const auto raw = env->lookup_binding(names_copy[i]);
            if (!raw)
                return -1;
            types::EvalValue v = *raw;
            std::uint64_t ci = std::numeric_limits<std::uint64_t>::max();
            if (types::is_cell(v)) {
                ci = static_cast<std::uint64_t>(types::as_cell_id(v));
                if (ci >= cells.size())
                    return -1;
                v = cells[ci];
            }
            if (mutated_copy[i] != 0 && ci == std::numeric_limits<std::uint64_t>::max())
                return -1;
            const auto kind = while_tier_value_kind(v);
            if (kind == 0 || (i < kinds_copy.size() && kinds_copy[i] != kind))
                return -1;
            values.push_back(v);
            cell_ids.push_back(ci);
        }
    }
    auto out = tier_run_native(*slot_ref, types::make_void(), values);
    if (!out) {
        slot_ref->state.store(3, std::memory_order_release);
        return refuse("native loop call deopted or refused");
    }
    if (!names_copy.empty()) {
        std::vector<types::EvalValue> updated;
        updated.reserve(names_copy.size());
        types::EvalValue cur = *out;
        for (std::size_t i = 0; i < names_copy.size(); ++i) {
            if (!types::is_pair(cur)) {
                slot_ref->state.store(3, std::memory_order_release);
                return refuse("native loop state result is not a list");
            }
            const auto pid = static_cast<std::uint64_t>(types::as_pair_idx(cur));
            const auto car = evaluator_.eval_pair_field_for_tier(pid, /*want_car=*/true);
            const auto cdr = evaluator_.eval_pair_field_for_tier(pid, /*want_car=*/false);
            if (!car || !cdr) {
                slot_ref->state.store(3, std::memory_order_release);
                return refuse("native loop state result out of range");
            }
            updated.push_back(*car);
            cur = *cdr;
        }
        if (!types::is_void(cur)) {
            slot_ref->state.store(3, std::memory_order_release);
            return refuse("native loop state result is an improper list");
        }
        bool wrote = false;
        for (std::size_t i = 0; i < names_copy.size(); ++i) {
            if (mutated_copy[i] == 0)
                continue;
            if (i >= cell_ids.size() || cell_ids[i] >= evaluator_.cells().size()) {
                slot_ref->state.store(3, std::memory_order_release);
                return refuse("captured cell vanished before writeback");
            }
            evaluator_.store_cell_value(cell_ids[i], updated[i]);
            wrote = true;
        }
        if (wrote)
            evaluator_.bump_cell_store_gen();
    }
    if (tier_jit_trace())
        std::fprintf(stderr, "[tier4682] while %u native call ok\n", node_id);
    return 1;
}
} // namespace aura::compiler
