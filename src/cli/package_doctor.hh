// package_doctor.hh — Issue #5818: `aura pkg doctor [--json]`.
#ifndef AURA_CLI_PACKAGE_DOCTOR_HH
#define AURA_CLI_PACKAGE_DOCTOR_HH

#include <filesystem>
#include <optional>

namespace aura::cli {

// Report the external programs, libraries, environment and cache the package
// manager depends on, and what the project at `project` (if any) still needs.
// Checks only; installs nothing. Returns the process exit code: 0 when no
// check failed, 1 otherwise.
[[nodiscard]] int run_pkg_doctor(const std::optional<std::filesystem::path>& project, bool json);

} // namespace aura::cli

#endif // AURA_CLI_PACKAGE_DOCTOR_HH
