// package_lint.hh — static package capability check (#5815).
//
// aura pkg lint walks each exported module's require closure and compares
// the effects inferred from reached calls with [package] capabilities.
// The effect names come from infer_required_effects_from_name. This header
// does not enforce anything at run time.

#ifndef AURA_COMPILER_PACKAGE_LINT_HH
#define AURA_COMPILER_PACKAGE_LINT_HH

#include <filesystem>
#include <string>

namespace aura::compiler::pkglint {

// Human text is split so `aura publish` can print warnings without failing.
// `errors`, `warnings`, and `unknown` end with a newline when they are not
// empty. `summary` does not. `json` is one object and carries the same facts.
struct Report {
    bool ok = false;
    std::string errors;
    std::string warnings;
    std::string unknown;
    std::string summary;
    std::string json;
};

[[nodiscard]] Report lint_package(const std::filesystem::path& root);

} // namespace aura::compiler::pkglint

#endif
