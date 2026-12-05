// std_retired.hh — lib/std modules that #5710 removed from std.
//
// docs/stdlib/layering.md is the boundary. A forwarded name resolves to
// the module that now holds the same exports, for one release, and the
// loader prints one stderr warning per process. A removed name has no std
// replacement; the require fails and the failure names where it went.
// scripts/coverage/checks/check_stdlib_layering.py keeps this list and
// the "Retired" table of layering.md in step.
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

// "std/<stem>" or "std/<stem>.aura" → its retired row, else nullptr.
[[nodiscard]] inline const StdRetired* std_retired(std::string_view spec) noexcept {
    constexpr std::string_view kStd = "std/";
    constexpr std::string_view kExt = ".aura";
    if (!spec.starts_with(kStd))
        return nullptr;
    spec.remove_prefix(kStd.size());
    if (spec.ends_with(kExt))
        spec.remove_suffix(kExt.size());
    for (const StdRetired& row : kStdRetired) {
        if (row.stem == spec)
            return &row;
    }
    return nullptr;
}

// The spec a forwarded name loads instead; nullopt when the name is not forwarded.
[[nodiscard]] inline std::optional<std::string> std_forward_spec(std::string_view spec) {
    const StdRetired* row = std_retired(spec);
    if (row == nullptr || row->forward.empty())
        return std::nullopt;
    return std::string("std/") + std::string(row->forward);
}

} // namespace aura::module_search

#endif // AURA_COMPILER_STD_RETIRED_HH
