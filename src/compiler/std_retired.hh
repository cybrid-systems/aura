#include "core/scale_constants.hh"
// std_retired.hh — lib/std modules that left std, or are leaving it.
//
// docs/stdlib/layering.md is the boundary.
//
// kStdRetired (#5710): a forwarded name resolves to the std module that now
// holds the same exports, until removed_in, with one stderr warning per
// process. A removed name has no std replacement; the require fails and the
// failure names where it went.
//
// kStdLeaving (#5693): a module that leaves std for a package. `require`
// prints one stderr warning that names the package. Once the module has
// moved (#5707), the file lives in lib/contrib/<package>/<stem>.aura, laid
// out as that package, and "std/<stem>" resolves there until removed_in.
// lib/contrib is not on the std search path for any other spec.
//
// since is the version that moved the name. removed_in is the version that
// deletes the forward (0.3.14 for the 0.3.9 moves). kStdProductVersion is
// the version this tree ships. A row with removed_in <= that version must
// not stay in the array: stdlib_layering.py fails and names it.
// AURA_STD_AS_OF=X.Y.Z judges the table as of that version for one process,
// so a test can expire a forward without leaving a due row in this array.
// AURA_STD_LEAVING=deny makes the leaving and merged-into-std warnings
// errors (--deny-std-leaving sets the same variable).
//
// scripts/coverage/modules/stdlib_layering.py keeps both lists and the
// tables of layering.md in step.
#ifndef AURA_COMPILER_STD_RETIRED_HH
#define AURA_COMPILER_STD_RETIRED_HH

#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>

namespace aura::module_search {

// The release this tree's forwards are judged against. AURA_BUILD_VERSION
// may be dev or nightly, which is not a product version.
inline constexpr std::string_view kStdProductVersion = "0.3.13";

struct StdVersion {
    int major = 0;
    int minor = 0;
    int patch = 0;
};

[[nodiscard]] constexpr bool parse_std_version(std::string_view text, StdVersion& out) noexcept {
    out = {};
    int part = 0;
    bool any = false;
    for (const char digit : text) {
        if (digit == '.') {
            if (!any || part == 2)
                return false;
            ++part;
            any = false;
            continue;
        }
        if (digit < '0' || digit > '9')
            return false;
        any = true;
        int& slot = part == 0 ? out.major : (part == 1 ? out.minor : out.patch);
        if (slot > ::aura::scale::kNinetyNine)
            return false;
        slot = slot * 10 + (digit - '0');
    }
    return any && part == 2;
}

[[nodiscard]] constexpr bool std_version_ge(StdVersion current, StdVersion due) noexcept {
    if (current.major != due.major)
        return current.major > due.major;
    if (current.minor != due.minor)
        return current.minor > due.minor;
    return current.patch >= due.patch;
}

// Product version, or AURA_STD_AS_OF when that is X.Y.Z. An empty or
// malformed override is ignored so a stray variable cannot expire every row.
[[nodiscard]] inline StdVersion std_current_version() noexcept {
    StdVersion current;
    if (const char* as_of = std::getenv("AURA_STD_AS_OF");
        as_of != nullptr && *as_of != '\0' && parse_std_version(as_of, current))
        return current;
    if (!parse_std_version(kStdProductVersion, current))
        current = {};
    return current;
}

[[nodiscard]] inline bool std_forward_expired(std::string_view removed_in) noexcept {
    StdVersion due;
    if (!parse_std_version(removed_in, due))
        return false;
    return std_version_ge(std_current_version(), due);
}

[[nodiscard]] inline bool std_leaving_denied() noexcept {
    const char* value = std::getenv("AURA_STD_LEAVING");
    return value != nullptr && std::string_view(value) == "deny";
}

struct StdRetired {
    std::string_view stem;
    std::string_view forward; // std module stem that now holds it, or "" when removed
    std::string_view since;
    std::string_view removed_in;
    std::string_view hint; // what to use instead
};

inline constexpr StdRetired kStdRetired[] = {
    {"synthesize-v2", "synthesize", "0.3.9", "0.3.14", "(require \"std/synthesize\" all:)"},
    {"pipeline", "synthesize", "0.3.9", "0.3.14", "(require \"std/synthesize\" all:)"},
    {"compat", "", "0.3.9", "0.3.14",
     "the engine forms (query :children (query :parent n)), (query :find name), and (query "
     ":by-marker m)"},
    {"edsl-test-harness", "", "0.3.9", "0.3.14", "std/test (test-case / check)"},
    {"ast-viz", "", "0.3.9", "0.3.14", "tools/ast-viz.aura in the aura source tree"},
    {"bench", "", "0.3.9", "0.3.14", "tests/bench/bench.aura in the aura source tree"},
};

struct StdLeaving {
    std::string_view stem;
    std::string_view package;
    std::string_view issue;
    bool moved; // the file is lib/contrib/<package>/<stem>.aura, not lib/std
    std::string_view since;
    std::string_view removed_in;
};

inline constexpr StdLeaving kStdLeaving[] = {
    {"abc", "aura-evo-algos", "#5707", true, "0.3.9", "0.3.14"},
    {"algo-select", "aura-evo-algos", "#5707", true, "0.3.9", "0.3.14"},
    {"ant", "aura-evo-algos", "#5707", true, "0.3.9", "0.3.14"},
    {"boids", "aura-evo-algos", "#5707", true, "0.3.9", "0.3.14"},
    {"cgen", "aura-kir", "#5708", true, "0.3.9", "0.3.14"},
    {"fss", "aura-evo-algos", "#5707", true, "0.3.9", "0.3.14"},
    {"git", "aura-git", "#5709", true, "0.3.9", "0.3.14"},
    {"hyper-heuristic", "aura-evo-algos", "#5707", true, "0.3.9", "0.3.14"},
    {"kir", "aura-kir", "#5708", true, "0.3.9", "0.3.14"},
    {"kir-build", "aura-kir", "#5708", true, "0.3.9", "0.3.14"},
    {"kir-gpu", "aura-kir", "#5708", true, "0.3.9", "0.3.14"},
    {"kir-sched", "aura-kir", "#5708", true, "0.3.9", "0.3.14"},
    {"mcp", "aura-mcp", "#5709", true, "0.3.9", "0.3.14"},
    {"moead", "aura-evo-algos", "#5707", true, "0.3.9", "0.3.14"},
    {"negative", "aura-evo-algos", "#5707", true, "0.3.9", "0.3.14"},
    {"pareto", "aura-evo-algos", "#5707", true, "0.3.9", "0.3.14"},
    {"portfolio", "aura-evo-algos", "#5707", true, "0.3.9", "0.3.14"},
    {"pso", "aura-evo-algos", "#5707", true, "0.3.9", "0.3.14"},
    {"qd", "aura-evo-algos", "#5707", true, "0.3.9", "0.3.14"},
    {"surrogate", "aura-evo-algos", "#5707", true, "0.3.9", "0.3.14"},
    {"swarm", "aura-evo-algos", "#5707", true, "0.3.9", "0.3.14"},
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
// nullopt when the name is neither, or when the forward's removed_in has
// been reached (the require then fails and names the migration).
[[nodiscard]] inline std::optional<std::string> std_forward_spec(std::string_view spec) {
    if (const StdRetired* row = std_retired(spec); row != nullptr && !row->forward.empty()) {
        if (std_forward_expired(row->removed_in))
            return std::nullopt;
        return std::string("std/") + std::string(row->forward);
    }
    if (const StdLeaving* row = std_leaving(spec); row != nullptr && row->moved) {
        if (std_forward_expired(row->removed_in))
            return std::nullopt;
        return std::string("contrib/") + std::string(row->package) + "/" + std::string(row->stem);
    }
    return std::nullopt;
}

} // namespace aura::module_search

#endif // AURA_COMPILER_STD_RETIRED_HH
