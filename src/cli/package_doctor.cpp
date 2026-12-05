// package_doctor.cpp — Issue #5818: see package_doctor.hh.

#include "cli/package_doctor.hh"

#include "compiler/json_escape.hh"
#include "compiler/package_fetch_guard.hh"
#include "compiler/package_native.hh"
#include "compiler/package_roots.hh"

#include <unistd.h>

#include <cstdint>
#include <cstdlib>
#include <format>
#include <print>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace aura::cli {
namespace {

    namespace fs = std::filesystem;
    namespace guard = aura::pkg::guard;

    enum class Status : std::uint8_t { Ok, Warn, Fail };

    std::string_view status_name(Status status) {
        switch (status) {
            case Status::Ok:
                return "ok";
            case Status::Warn:
                return "warn";
            case Status::Fail:
                return "fail";
        }
        return "fail";
    }

    struct Check {
        std::string name;
        Status status = Status::Ok;
        std::string detail;
        std::string hint;
    };

    std::string first_line(std::string_view text) {
        const auto eol = text.find('\n');
        std::string line(text.substr(0, eol));
        while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
            line.pop_back();
        return line;
    }

    // Needed by the project, and not only on the archive fallback path?
    bool required(const std::vector<aura::pkg::ToolNeed>& needs, std::string_view tool,
                  bool& any_use) {
        any_use = false;
        bool hard = false;
        for (const auto& need : needs) {
            if (need.tool != tool)
                continue;
            any_use = true;
            hard = hard || !need.fallback;
        }
        return hard;
    }

    std::string install_hint(std::string_view program) {
        return std::format("install {} (Debian/Ubuntu: apt install {}; Fedora/openEuler: dnf "
                           "install {}) or put it on PATH",
                           program, program, program);
    }

    Check program_check(guard::Tool tool, const std::vector<aura::pkg::ToolNeed>& needs,
                        bool have_project) {
        const std::string program(guard::tool_program(tool));
        Check check{"tool:" + program, Status::Ok, "", ""};
        const std::string path = guard::find_on_path(program);
        bool used = false;
        const bool hard = required(needs, program, used);
        if (path.empty()) {
            check.status = hard ? Status::Fail : Status::Warn;
            check.detail =
                std::format("{} not found on PATH ({})", program, guard::tool_purpose(tool));
            if (have_project && !used)
                check.detail += "; this project does not need it";
            else if (used && !hard)
                check.detail += "; this project needs it only if git cannot fetch";
            check.hint = install_hint(program == "zstd" ? "zstd" : program);
            return check;
        }
        std::string version;
        std::string error;
        const std::vector<std::string> args{tool == guard::Tool::Zstd ? "-V" : "--version"};
        if (guard::run_tool(tool, args, &version, error) == guard::RunStatus::Ok)
            check.detail = std::format("{} ({})", path, first_line(version));
        else
            check.detail = path;
        return check;
    }

    Check env_check(const char* name, bool path_like) {
        Check check{std::string("env:") + name, Status::Ok, "", ""};
        const char* raw = std::getenv(name);
        if (raw == nullptr || *raw == '\0') {
            check.detail = "unset";
            return check;
        }
        const std::string value(raw);
        check.detail = value;
        if (!path_like)
            return check;
        std::string local = value;
        if (local.starts_with("file://"))
            local.erase(0, 7);
        else if (local.find("://") != std::string::npos) {
            if (local.starts_with("http://") && !guard::limits().allow_insecure) {
                check.status = Status::Fail;
                check.hint = "use https:// or set AURA_PKG_ALLOW_INSECURE=1";
            }
            return check;
        }
        std::error_code ec;
        if (!fs::is_directory(local, ec) || ::access(local.c_str(), R_OK | X_OK) != 0) {
            check.status = Status::Fail;
            check.detail += " (not a readable directory)";
            check.hint = std::format("fix or unset {}", name);
        }
        return check;
    }

    Check cache_check() {
        Check check{"cache", Status::Ok, "", ""};
        const char* home = std::getenv("HOME");
        if (home == nullptr || *home == '\0') {
            check.status = Status::Fail;
            check.detail = "HOME is not set";
            check.hint = "set HOME; the cache lives in $HOME/.aura/pkg";
            return check;
        }
        const fs::path cache = fs::path(home) / ".aura" / "pkg";
        fs::path probe = cache;
        std::error_code ec;
        while (!probe.empty() && !fs::exists(probe, ec))
            probe = probe.parent_path();
        if (probe.empty() || ::access(probe.c_str(), W_OK | X_OK) != 0) {
            check.status = Status::Fail;
            check.detail = std::format("{} is not writable", cache.string());
            check.hint = "make the directory writable, or use aura vendor and --frozen";
            return check;
        }
        const auto space = fs::space(probe, ec);
        if (ec) {
            check.detail = cache.string();
            return check;
        }
        constexpr std::uintmax_t kMiB = 1024U * 1024U;
        check.detail = std::format("{} ({} MiB free)", cache.string(), space.available / kMiB);
        if (space.available < 256U * kMiB) {
            check.status = Status::Warn;
            check.hint = "less than 256 MiB free for the package cache";
        }
        return check;
    }

} // namespace

int run_pkg_doctor(const std::optional<fs::path>& project, bool json) {
    std::vector<Check> checks;
    std::vector<aura::pkg::ToolNeed> needs;
    std::string lock_note;
    if (project) {
        std::string error;
        std::error_code ec;
        if (!fs::is_regular_file(*project / "aura.lock", ec))
            lock_note = "no aura.lock yet; run aura fetch to resolve it";
        else if (!aura::pkg::project_tool_needs(*project, needs, error))
            checks.push_back(Check{"project", Status::Fail, error, "fix aura.lock"});
    }
    const bool have_lock = project && lock_note.empty();
    for (const auto tool :
         {guard::Tool::Git, guard::Tool::Curl, guard::Tool::Tar, guard::Tool::Zstd})
        checks.push_back(program_check(tool, needs, have_lock));
    {
        Check lib{"lib:libzstd", Status::Ok, "", ""};
        std::string detail;
        bool used = false;
        const bool hard = required(needs, "libzstd", used);
        if (aura::pkg::zstd_library_status(detail)) {
            lib.detail = detail;
        } else {
            lib.status = hard ? Status::Fail : Status::Warn;
            lib.detail = detail;
            if (have_lock && !used)
                lib.detail += "; this project has no native package";
            lib.hint = "install libzstd1 (Debian/Ubuntu) or libzstd (Fedora/openEuler), or set "
                       "AURA_PKG_LIBZSTD";
        }
        checks.push_back(std::move(lib));
    }
    checks.push_back(env_check("AURA_PKG_INDEX", true));
    checks.push_back(env_check("AURA_PKG_MIRROR", true));
    checks.push_back(env_check("AURA_PKG_OFFLINE", false));
    checks.push_back(cache_check());

    std::string needs_text;
    if (!project)
        needs_text = "no project (no aura.toml here or above)";
    else if (!lock_note.empty())
        needs_text = lock_note;
    else if (needs.empty())
        needs_text = "no external tools needed";
    bool ok = true;
    for (const auto& check : checks)
        ok = ok && check.status != Status::Fail;

    if (json) {
        std::string out = "{\"command\":\"pkg doctor\",\"ok\":";
        out += ok ? "true" : "false";
        out += ",\"project\":";
        if (project) {
            out.push_back('"');
            aura::json::escape_into(out, project->string());
            out.push_back('"');
        } else {
            out += "null";
        }
        out += ",\"checks\":[";
        for (std::size_t i = 0; i < checks.size(); ++i) {
            const auto& check = checks[i];
            if (i != 0)
                out.push_back(',');
            out += "{\"name\":\"";
            aura::json::escape_into(out, check.name);
            out += std::format("\",\"status\":\"{}\",\"detail\":\"", status_name(check.status));
            aura::json::escape_into(out, check.detail);
            out += "\",\"hint\":\"";
            aura::json::escape_into(out, check.hint);
            out += "\"}";
        }
        out += "],\"needs\":[";
        for (std::size_t i = 0; i < needs.size(); ++i) {
            const auto& need = needs[i];
            if (i != 0)
                out.push_back(',');
            out += "{\"tool\":\"";
            aura::json::escape_into(out, need.tool);
            out += "\",\"package\":\"";
            aura::json::escape_into(out, need.package);
            out += "\",\"why\":\"";
            aura::json::escape_into(out, need.why);
            out += std::format("\",\"fallback\":{}}}", need.fallback ? "true" : "false");
        }
        out += "],\"summary\":\"";
        aura::json::escape_into(out, needs_text);
        out += "\"}";
        std::println("{}", out);
        return ok ? 0 : 1;
    }
    for (const auto& check : checks) {
        std::println("{:<5}{:<18}{}", status_name(check.status), check.name, check.detail);
        if (!check.hint.empty())
            std::println("     {:<18}hint: {}", "", check.hint);
    }
    if (!needs_text.empty()) {
        std::println("project: {}", needs_text);
    } else {
        std::println("project needs:");
        for (const auto& need : needs)
            std::println("  {:<8}{:<16}{}{}", need.tool, need.package, need.why,
                         need.fallback ? " (fallback)" : "");
    }
    return ok ? 0 : 1;
}

} // namespace aura::cli
