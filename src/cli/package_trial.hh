// package_trial.hh — aura evo pkg-trial / pkg-rollback (#5704).
//
// Upgrading packages is a gated evolution. pkg-trial installs the new lock
// in place, runs the project's replay set (aura test, optionally aura
// bus-repro FILE) in child processes, and puts the old lock back. The new
// lock is kept only when the baseline passes and every candidate run
// passes. Each decision is one evo log record with both lock hashes, and
// every lock it saw is kept under .aura/evo/locks/<sha256>.lock, so a
// rollback is a switch back to the old lock (restart or reload the process
// that loaded the package).
#ifndef AURA_CLI_PACKAGE_TRIAL_HH
#define AURA_CLI_PACKAGE_TRIAL_HH

#include <filesystem>

namespace aura::cli {

// argv[2] is "pkg-trial" or "pkg-rollback"; project holds aura.toml.
[[nodiscard]] int run_package_trial_command(const std::filesystem::path& project, int argc,
                                            char** argv);

} // namespace aura::cli

#endif // AURA_CLI_PACKAGE_TRIAL_HH
