// lifecycle_cone.hh — dependency cone radius for mutate:rebind budgets and
// (engine:metrics "lifecycle:cone" name). Reuses the DefUseIndex callers
// relationship (the same graph dirty propagation marks on rebind) and also
// counts free value references (issue #6265): a top-level define that passes
// the target as a first-class value — e.g. (apply1 ho_target x) / (map f xs)
// — is part of the affected cone even when it never appears in call-head
// position.
//
// Cone semantics: the target define plus every define that transitively calls
// it OR freely references it as a value. `dependents` lists those defines
// (excluding the target), `size` counts the whole affected set
// (target + dependents), `radius` is the maximum hop distance. The computation
// is read-only and runs only at mutation boundaries / metrics queries, never
// on the execution hot path.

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

namespace detail {

    [[nodiscard]] inline std::string enclosing_define_name(aura::ast::FlatAST& flat,
                                                           const aura::ast::StringPool& pool,
                                                           aura::ast::NodeId site) {
        aura::ast::NodeId cur = site;
        for (std::size_t steps = 0; steps < flat.size(); ++steps) {
            if (cur == aura::ast::NULL_NODE || cur >= flat.size() || flat.is_free_slot(cur))
                break;
            const auto node = flat.get(cur);
            if (node.tag == aura::ast::NodeTag::Define ||
                node.tag == aura::ast::NodeTag::MacroDef ||
                node.tag == aura::ast::NodeTag::DefineType) {
                if (node.sym_id != aura::ast::INVALID_SYM)
                    return std::string(pool.resolve(node.sym_id));
                break;
            }
            const auto parent = flat.parent_of(cur);
            if (parent == cur)
                break;
            cur = parent;
        }
        return {};
    }

    // Collect Variable use sites of `sym` that are not call heads already covered
    // by callers_of. Cold path only (mutation budget / metrics).
    [[nodiscard]] inline std::vector<aura::ast::NodeId>
    value_reference_sites(aura::ast::FlatAST& flat, aura::ast::SymId sym) {
        std::vector<aura::ast::NodeId> sites;
        if (sym == aura::ast::INVALID_SYM)
            return sites;
        const std::size_t n = flat.size();
        sites.reserve(8);
        for (aura::ast::NodeId id = 0; id < n; ++id) {
            if (flat.is_free_slot(id))
                continue;
            const auto node = flat.get(id);
            if (node.tag != aura::ast::NodeTag::Variable || node.sym_id != sym)
                continue;
            const auto parent = flat.parent_of(id);
            if (parent != aura::ast::NULL_NODE && parent < n && !flat.is_free_slot(parent)) {
                const auto pv = flat.get(parent);
                // Call-head position is already reported by query_callers_indexed.
                if (pv.tag == aura::ast::NodeTag::Call && !pv.children.empty() && pv.child(0) == id)
                    continue;
            }
            sites.push_back(id);
        }
        return sites;
    }

} // namespace detail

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

    auto consider_site = [&](aura::ast::NodeId site, std::uint32_t depth) {
        if (site == aura::ast::NULL_NODE || site >= flat.size() || flat.is_free_slot(site))
            return;
        const std::string enclosing = detail::enclosing_define_name(flat, pool, site);
        if (enclosing.empty())
            return;
        const auto dep_sym = pool.intern(enclosing);
        if (dep_sym == aura::ast::INVALID_SYM || visited.contains(dep_sym))
            return;
        if (flat.defines_for_sym(dep_sym).empty())
            return;
        visited.insert(dep_sym);
        dependent_syms.emplace(enclosing, dep_sym);
        const std::uint32_t next_depth = depth + 1;
        if (next_depth > out.radius)
            out.radius = next_depth;
        pending.push_back({dep_sym, next_depth});
    };

    while (!pending.empty()) {
        const WorkItem item = pending.back();
        pending.pop_back();
        for (aura::ast::NodeId call_node : callers_of(item.sym))
            consider_site(call_node, item.depth);
        // Issue #6265: first-class / higher-order references.
        for (aura::ast::NodeId use_node : detail::value_reference_sites(flat, item.sym))
            consider_site(use_node, item.depth);
    }
    out.dependents.reserve(dependent_syms.size());
    for (const auto& kv : dependent_syms)
        out.dependents.push_back(kv.first);
    std::sort(out.dependents.begin(), out.dependents.end());
    out.size = out.dependents.size() + 1; // target + dependents
    return out;
}

} // namespace aura::compiler::lifecycle_cone

#endif // AURA_COMPILER_LIFECYCLE_CONE_HH
