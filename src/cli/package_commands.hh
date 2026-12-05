// package_commands.hh — aura add / remove / update / fetch / verify (#5703).
// tree, why, and outdated read the lock (#5813) and do not write it.
//
// add, remove, and update edit [dependencies] in aura.toml as text (comments
// and order stay), then re-resolve aura.lock with the same selection as
// aura run. A failed resolution or fetch restores both files. fetch and
// verify read aura.lock only. Commands take --json (one object on stdout).
// add, remove, update, and fetch also take --offline
// (AURA_PKG_OFFLINE=1: vendor and cache only).
#ifndef AURA_CLI_PACKAGE_COMMANDS_HH
#define AURA_CLI_PACKAGE_COMMANDS_HH

#include <filesystem>
#include <string>
#include <string_view>

namespace aura::cli {

// Exclusive flock on <project>/.aura/pkg.flock for add, remove, update, and
// vendor. The wait is bounded; failure reports lock busy and the holder pid.
// The lock drops when this object is destroyed, including after kill -9 of
// the process that held it.
class ProjectEditLock {
public:
    ProjectEditLock() = default;
    ProjectEditLock(const ProjectEditLock&) = delete;
    ProjectEditLock& operator=(const ProjectEditLock&) = delete;
    ~ProjectEditLock();

    [[nodiscard]] bool acquire(const std::filesystem::path& project, std::string& error);

private:
    int fd_ = -1;
};

// True for the commands this file implements.
[[nodiscard]] bool is_package_command(std::string_view sub);

// argv[1] is the command; project is the directory that holds aura.toml.
[[nodiscard]] int run_package_command(const std::filesystem::path& project, int argc, char** argv);

// aura cache ls|prune|clean|verify. No project is required.
[[nodiscard]] int run_cache_command(int argc, char** argv);

} // namespace aura::cli

#endif // AURA_CLI_PACKAGE_COMMANDS_HH
