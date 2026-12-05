// package_commands.hh — aura add / remove / update / fetch / verify (#5703).
//
// add, remove, and update edit [dependencies] in aura.toml as text (comments
// and order stay), then re-resolve aura.lock with the same selection as
// aura run. A failed resolution or fetch restores both files. fetch and
// verify read aura.lock only. Every command takes --json (one object on
// stdout) and --offline (AURA_PKG_OFFLINE=1: vendor and cache only).
#ifndef AURA_CLI_PACKAGE_COMMANDS_HH
#define AURA_CLI_PACKAGE_COMMANDS_HH

#include <filesystem>
#include <string_view>

namespace aura::cli {

// True for the commands this file implements.
[[nodiscard]] bool is_package_command(std::string_view sub);

// argv[1] is the command; project is the directory that holds aura.toml.
[[nodiscard]] int run_package_command(const std::filesystem::path& project, int argc,
                                      char** argv);

} // namespace aura::cli

#endif // AURA_CLI_PACKAGE_COMMANDS_HH
