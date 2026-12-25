// lifecycle_cone.hh — dependency cone radius for mutate:rebind budgets and
// (engine:metrics "lifecycle:cone" name). Reuses the DefUseIndex callers
// relationship (the same graph dirty propagation marks on rebind).
//
// Cone semantics: the target define plus every define that transitively calls
// it. `dependents` lists the callers (excluding the target), `size` counts the
// whole affected set (target + dependents), `radius` is the maximum caller
// hop distance. The computation is read-only and runs only at mutation
// boundaries / metrics queries, never on the execution hot path.

#ifndef AURA_COMPILER_LIFECYCLE_CONE_HH
#define AURA_COMPILER_LIFECYCLE_CONE_HH

#if !defined(AURA_HAVE_STD_MODULE)
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#endif

namespace aura::compiler::lifecycle_cone {

struct Cone {
    bool found = false;
    std::string name;
    std::vector<std::string> dependents;
    std::size_t size = 0;
    std::uint32_t radius = 0;
};

template <typename CallersFn>
[[nodiscard]] inline Cone compute(aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
                                  std::string_view name, CallersFn&& callers_of) {
    Cone out;
    out.name.assign(name);
    const auto target_sym = pool.intern(name);
    if (target_sym == aura::ast::INVALID_SYM)
        return out;
    auto target_defs = flat.defines_for_sym(target_sym);
    if (target_defs.empty()) {
        // Last-resort lookup keeps the query correct for flats whose define
        // index has not been built yet.
        const auto found = flat.find_define_by_name(pool, name);
        if (!found)
            return out;
    }
    out.found = true;
    struct WorkItem {
        aura::ast::SymId sym;
        std::uint32_t depth;
    };
    std::vector<WorkItem> pending;
    pending.push_back({target_sym, 0});
    std::unordered_set<aura::ast::SymId> visited;
    visited.insert(target_sym);
    std::unordered_map<std::string, aura::ast::SymId> dependent_syms;
    while (!pending.empty()) {
        const WorkItem item = pending.back();
        pending.pop_back();
        for (aura::ast::NodeId call_node : callers_of(item.sym)) {
            if (call_node == aura::ast::NULL_NODE || call_node >= flat.size() ||
                flat.is_free_slot(call_node))
                continue;
            aura::ast::NodeId cur = call_node;
            std::string enclosing;
            for (std::size_t steps = 0; steps < flat.size(); ++steps) {
                if (cur == aura::ast::NULL_NODE || cur >= flat.size() || flat.is_free_slot(cur))
                    break;
                const auto node = flat.get(cur);
                if (node.tag == aura::ast::NodeTag::Define ||
                    node.tag == aura::ast::NodeTag::MacroDef ||
                    node.tag == aura::ast::NodeTag::DefineType) {
                    if (node.sym_id != aura::ast::INVALID_SYM)
                        enclosing = std::string(pool.resolve(node.sym_id));
                    break;
                }
                const auto parent = flat.parent_of(cur);
                if (parent == cur)
                    break;
                cur = parent;
            }
            if (enclosing.empty())
                continue;
            const auto dep_sym = pool.intern(enclosing);
            if (dep_sym == aura::ast::INVALID_SYM || visited.contains(dep_sym))
                continue;
            if (flat.defines_for_sym(dep_sym).empty())
                continue;
            visited.insert(dep_sym);
            dependent_syms.emplace(enclosing, dep_sym);
            const std::uint32_t depth = item.depth + 1;
            if (depth > out.radius)
                out.radius = depth;
            pending.push_back({dep_sym, depth});
        }
    }
    out.dependents.reserve(dependent_syms.size());
    for (const auto& [dep_name, dep_sym] : dependent_syms) {
        (void)dep_sym;
        out.dependents.push_back(dep_name);
    }
    std::sort(out.dependents.begin(), out.dependents.end());
    out.size = out.dependents.size() + 1;
    return out;
}

} // namespace aura::compiler::lifecycle_cone

#endif // AURA_COMPILER_LIFECYCLE_CONE_HH
