// std_retired.hh — lib/std modules that left std, or are leaving it.
//
// docs/stdlib/layering.md is the boundary.
//
// kStdRetired (#5710): a forwarded name resolves to the std module that now
// holds the same exports, for one release, with one stderr warning per
// process. A removed name has no std replacement; the require fails and the
// failure names where it went.
//
// kStdLeaving (#5693): a module that leaves std for a package. `require`
// prints one stderr warning that names the package. Once the module has
// moved (#5707), the file lives in lib/contrib/<package>/<stem>.aura, laid
// out as that package, and "std/<stem>" resolves there for one release.
// lib/contrib is not on the std search path for any other spec.
//
// scripts/coverage/checks/check_stdlib_layering.py keeps both lists and the
// tables of layering.md in step.
#ifndef AURA_COMPILER_STD_RETIRED_HH
#define AURA_COMPILER_STD_RETIRED_HH

#include <optional>
#include <string>
#include <string_view>

namespace aura::module_search {

struct StdRetired {
    std::string_view stem;
    std::string_view forward; // std module stem that now holds it, or "" when removed
    std::string_view hint;    // what to use instead
};

inline constexpr StdRetired kStdRetired[] = {
    {"synthesize-v2", "synthesize", "(require \"std/synthesize\" all:)"},
    {"pipeline", "synthesize", "(require \"std/synthesize\" all:)"},
    {"compat", "",
     "the engine forms (query :children (query :parent n)), (query :find name), and (query "
     ":by-marker m)"},
    {"edsl-test-harness", "", "std/test (test-case / check)"},
    {"ast-viz", "", "tools/ast-viz.aura in the aura source tree"},
    {"bench", "", "tests/bench/bench.aura in the aura source tree"},
};

struct StdLeaving {
    std::string_view stem;
    std::string_view package;
    std::string_view issue;
    bool moved; // the file is lib/contrib/<package>/<stem>.aura, not lib/std
};

inline constexpr StdLeaving kStdLeaving[] = {
    {"abc", "aura-evo-algos", "#5707", true},
    {"algo-select", "aura-evo-algos", "#5707", true},
    {"ant", "aura-evo-algos", "#5707", true},
    {"boids", "aura-evo-algos", "#5707", true},
    {"cgen", "aura-kir", "#5708", false},
    {"fss", "aura-evo-algos", "#5707", true},
    {"git", "aura-git", "#5709", false},
    {"hyper-heuristic", "aura-evo-algos", "#5707", true},
    {"kir", "aura-kir", "#5708", false},
    {"kir-build", "aura-kir", "#5708", false},
    {"kir-gpu", "aura-kir", "#5708", false},
    {"kir-sched", "aura-kir", "#5708", false},
    {"mcp", "aura-mcp", "#5709", false},
    {"moead", "aura-evo-algos", "#5707", true},
    {"negative", "aura-evo-algos", "#5707", true},
    {"pareto", "aura-evo-algos", "#5707", true},
    {"portfolio", "aura-evo-algos", "#5707", true},
    {"pso", "aura-evo-algos", "#5707", true},
    {"qd", "aura-evo-algos", "#5707", true},
    {"surrogate", "aura-evo-algos", "#5707", true},
    {"swarm", "aura-evo-algos", "#5707", true},
};

// "std/<stem>" or "std/<stem>.aura" → "<stem>", else "".
[[nodiscard]] inline std::string_view std_stem(std::string_view spec) noexcept {
    constexpr std::string_view kStd = "std/";
    constexpr std::string_view kExt = ".aura";
    if (!spec.starts_with(kStd))
        return {};
    spec.remove_prefix(kStd.size());
    if (spec.ends_with(kExt))
        spec.remove_suffix(kExt.size());
    if (spec.find('/') != std::string_view::npos)
        return {};
    return spec;
}

[[nodiscard]] inline const StdRetired* std_retired(std::string_view spec) noexcept {
    const std::string_view stem = std_stem(spec);
    if (stem.empty())
        return nullptr;
    for (const StdRetired& row : kStdRetired) {
        if (row.stem == stem)
            return &row;
    }
    return nullptr;
}

[[nodiscard]] inline const StdLeaving* std_leaving(std::string_view spec) noexcept {
    const std::string_view stem = std_stem(spec);
    if (stem.empty())
        return nullptr;
    for (const StdLeaving& row : kStdLeaving) {
        if (row.stem == stem)
            return &row;
    }
    return nullptr;
}

// The lib/-relative spec a std name loads instead: the std module a retired
// name forwards to, or the contrib package file a moved module lives in.
// nullopt when the name is neither.
[[nodiscard]] inline std::optional<std::string> std_forward_spec(std::string_view spec) {
    if (const StdRetired* row = std_retired(spec); row != nullptr && !row->forward.empty())
        return std::string("std/") + std::string(row->forward);
    if (const StdLeaving* row = std_leaving(spec); row != nullptr && row->moved)
        return std::string("contrib/") + std::string(row->package) + "/" + std::string(row->stem);
    return std::nullopt;
}

} // namespace aura::module_search

#endif // AURA_COMPILER_STD_RETIRED_HH
