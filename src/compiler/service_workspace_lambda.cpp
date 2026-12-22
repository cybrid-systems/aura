// service_workspace_lambda.cpp - CompilerService::workspace_lambda_free_name_unresolved
// moved out of the module interface (#5242). Move-only: the body is unchanged.

module;

#include <cstdio>

module aura.compiler.service;

import std;
import aura.core.ast;           // FlatAST / StringPool / NodeTag
import aura.compiler.evaluator; // Primitives

namespace aura::compiler {

[[nodiscard]] bool CompilerService::workspace_lambda_free_name_unresolved(
    const aura::ast::FlatAST& flat, const aura::ast::StringPool& pool, aura::ast::NodeId root,
    const std::string& self_name, decltype(ir_value_cell_bindings_)& value_cells,
    bool resolve_top_values, const decltype(ir_cache_)* ir_cache, EnvId closure_env) const {
    struct Walk {
        const aura::ast::FlatAST& f;
        const aura::ast::StringPool& p;
        const std::string& self_name;
        const Primitives& prims;
        decltype(ir_value_cell_bindings_)& cells;
        const Env& top;
        bool resolve_top;
        const decltype(ir_cache_)* cache;
        const Evaluator* ev = nullptr;
        EnvId closure_env = NULL_ENV_ID;
        bool hit = false;
        bool in_try = false;
        std::vector<std::unordered_set<std::string>> scopes;

        [[nodiscard]] bool local_bound(const std::string& nm) const {
            for (auto it = scopes.rbegin(); it != scopes.rend(); ++it) {
                if (it->count(nm) != 0)
                    return true;
            }
            return false;
        }
        [[nodiscard]] bool resolvable(std::string nm) {
            if (nm.empty() || nm[0] == ':')
                return true;
            if (local_bound(nm) || nm == self_name)
                return true;
            if (prims.slot_for_name(nm) < prims.slot_count())
                return true;
            // Issue #5969: a file-mode top-level value lives in an evaluator
            // cell. The service value-cell map can hold a stale row for the
            // same name (observed: N -> cell 0 while the live binding is
            // another cell), so the live top binding wins here. Record it so
            // lowering emits TopCellLoad; the tier slot samples top_bind_gen
            // and retires on any rebind. A non-cell top binding cannot be
            // lowered safely, so it stays unresolved.
            if (resolve_top) {
                if (auto v = top.lookup(nm)) {
                    if (types::is_cell(*v)) {
                        cells[std::move(nm)] = types::as_cell_id(*v);
                        return true;
                    }
                    return false;
                }
            }
            // Issue #5969/#5986: pre-#5969 specialization also accepted a
            // cached callee by name. The specialize path passes the cache
            // with resolve_top_values=false so workspace set-code/eval-current
            // still inlines helpers (e.g. inc in hot) without letting a
            // redefined top binding overwrite an older closure's IR binding.
            if (cache != nullptr && cache->count(nm) != 0)
                return true;
            // No live top binding (or live resolution disabled): an IR-only
            // value cell.
            if (cells.count(nm) != 0)
                return true;
            // Issue #6181: module closure handlers resolve captured module
            // bindings from the closure env frame. Cell bindings become a
            // TopCellLoad/TopCellStore cell index; value bindings remain
            // unresolved (cannot be mutated safely from native code).
            if (ev != nullptr && closure_env != NULL_ENV_ID) {
                if (auto raw = ev->lookup_raw_by_name_chain(closure_env, nm)) {
                    if (types::is_cell(*raw)) {
                        cells[std::move(nm)] = types::as_cell_id(*raw);
                        return true;
                    }
                    return false;
                }
            }
            return false;
        }
        static bool syntax_callee(std::string_view n) {
            return n == "list" || n == "with-arena" || n == "with-request-arena" ||
                   n == "performance-region" || n == "evolution-region" || n == "try" ||
                   n == "require" || n == "import" || n == "hash-ref" || n == "hash-remove!" ||
                   n == "hash-set!" || n == "cond" || n == "not" || n == "and" || n == "or" ||
                   n == "while";
        }
        void note_var(std::string nm) {
            if (!resolvable(nm)) {
                hit = true;
                if (const char* t = std::getenv("AURA_TIER_JIT_TRACE"); t && t[0] == '1')
                    std::fprintf(stderr, "[tier4682] unresolved free name: %s\n", nm.c_str());
            }
        }
        void walk(aura::ast::NodeId id) {
            if (hit || id == aura::ast::NULL_NODE || id >= f.size() || f.is_free_slot(id))
                return;
            auto nv = f.get(id);
            if (nv.tag == aura::ast::NodeTag::Quote)
                return;
            if (nv.tag == aura::ast::NodeTag::Lambda) {
                scopes.push_back({});
                for (auto pid : nv.params) {
                    auto pn = std::string(p.resolve(pid));
                    if (!pn.empty())
                        scopes.back().insert(std::move(pn));
                }
                for (auto c : nv.children)
                    walk(c);
                scopes.pop_back();
                return;
            }
            if (nv.tag == aura::ast::NodeTag::Let || nv.tag == aura::ast::NodeTag::LetRec) {
                const bool rec = nv.tag == aura::ast::NodeTag::LetRec;
                std::string nm;
                if (nv.sym_id != aura::ast::INVALID_SYM)
                    nm = std::string(p.resolve(nv.sym_id));
                const bool named = !nm.empty();
                if (rec && named) {
                    scopes.push_back({});
                    scopes.back().insert(nm);
                }
                if (!nv.children.empty())
                    walk(nv.child(0));
                if (!rec && named) {
                    scopes.push_back({});
                    scopes.back().insert(std::move(nm));
                }
                for (std::size_t i = 1; i < nv.children.size(); ++i)
                    walk(nv.child(i));
                if (named)
                    scopes.pop_back();
                return;
            }
            if (nv.tag == aura::ast::NodeTag::Begin) {
                scopes.push_back({});
                for (auto c : nv.children) {
                    if (c >= f.size() || f.is_free_slot(c))
                        continue;
                    auto cv = f.get(c);
                    if (cv.tag != aura::ast::NodeTag::Define || cv.sym_id == aura::ast::INVALID_SYM)
                        continue;
                    auto dn = std::string(p.resolve(cv.sym_id));
                    if (!dn.empty())
                        scopes.back().insert(std::move(dn));
                }
                for (auto c : nv.children)
                    walk(c);
                scopes.pop_back();
                return;
            }
            if (nv.tag == aura::ast::NodeTag::Define) {
                if (scopes.empty())
                    scopes.push_back({});
                if (nv.sym_id != aura::ast::INVALID_SYM) {
                    auto dn = std::string(p.resolve(nv.sym_id));
                    if (!dn.empty())
                        scopes.back().insert(std::move(dn));
                }
                for (auto c : nv.children)
                    walk(c);
                return;
            }
            if (nv.tag == aura::ast::NodeTag::Call && !nv.children.empty()) {
                std::string cname;
                const auto callee_id = nv.child(0);
                if (callee_id < f.size() && !f.is_free_slot(callee_id)) {
                    auto cal = f.get(callee_id);
                    if (cal.tag == aura::ast::NodeTag::Variable)
                        cname = std::string(p.resolve(cal.sym_id));
                }
                if (cname == "try") {
                    const bool saved = in_try;
                    in_try = true;
                    for (std::size_t i = 1; i < nv.children.size(); ++i)
                        walk(nv.child(i));
                    in_try = saved;
                    return;
                }
                if (cname == "catch" && in_try) {
                    // Issue #4594: (catch EXPR) is the handler expression,
                    // not a binder. A free name in EXPR must be noted.
                    if (nv.children.size() == 2) {
                        walk(nv.child(1));
                        return;
                    }
                    std::string var_name;
                    if (nv.children.size() >= 2) {
                        const auto binder_id = nv.child(1);
                        if (binder_id < f.size() && !f.is_free_slot(binder_id)) {
                            auto bf = f.get(binder_id);
                            if (bf.tag == aura::ast::NodeTag::Variable) {
                                var_name = std::string(p.resolve(bf.sym_id));
                            } else if (bf.tag == aura::ast::NodeTag::Call && !bf.children.empty()) {
                                const auto vn_id = bf.child(0);
                                if (vn_id < f.size() && !f.is_free_slot(vn_id)) {
                                    auto vn = f.get(vn_id);
                                    if (vn.tag == aura::ast::NodeTag::Variable)
                                        var_name = std::string(p.resolve(vn.sym_id));
                                }
                            }
                        }
                    }
                    scopes.push_back({});
                    if (!var_name.empty())
                        scopes.back().insert(std::move(var_name));
                    for (std::size_t i = 2; i < nv.children.size(); ++i)
                        walk(nv.child(i));
                    scopes.pop_back();
                    return;
                }
                if (syntax_callee(cname)) {
                    for (std::size_t i = 1; i < nv.children.size(); ++i)
                        walk(nv.child(i));
                    return;
                }
            }
            if (nv.tag == aura::ast::NodeTag::Variable) {
                note_var(std::string(p.resolve(nv.sym_id)));
                return;
            }
            for (auto c : nv.children)
                walk(c);
        }
    };
    Walk w{flat,
           pool,
           self_name,
           evaluator_.primitives(),
           value_cells,
           evaluator_.top_env(),
           resolve_top_values,
           ir_cache,
           &evaluator_,
           closure_env};
    w.walk(root);
    return w.hit;
}

} // namespace aura::compiler
