#include "core/scale_constants.hh"
// package_trial.cpp — aura evo pkg-trial / pkg-rollback (#5704).
#include "cli/package_trial.hh"

#include "cli/package_lock.hh"
#include "compiler/evo_log.hh"
#include "compiler/package_tree.hh"
#include "core/runtime_config.hh"

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <format>
#include <fstream>
#include <iostream>
#include <print>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>

namespace aura::cli {
namespace {

    namespace fs = std::filesystem;

    constexpr std::string_view kTrialUsage =
        "usage: aura evo pkg-trial NEW.lock [--manifest NEW.toml] [--runs N] [--bus FILE]\n"
        "                          [--timeout SEC] [--json]\n"
        "\n"
        "  NEW.lock is usually the lock aura update wrote in a scratch copy of the\n"
        "  project; the aura.toml beside it (or --manifest) comes with it, since\n"
        "  the lock must match its manifest. Install both in place, run the replay set (aura test "
        "--locked, and\n"
        "  aura bus-repro FILE when --bus is given) N times (default 3) in child\n"
        "  processes under the old lock and then under the new one, and keep the\n"
        "  new lock only when the baseline passes and every candidate run passes.\n"
        "  The old lock is restored on any other outcome. The decision is an evo\n"
        "  log record (kind pkg-trial) with both lock hashes.\n";
    constexpr std::string_view kRollbackUsage =
        "usage: aura evo pkg-rollback [SHA256] [--json]\n"
        "\n"
        "  Switch aura.lock back to a lock pkg-trial saved (default: the lock the\n"
        "  last kept trial replaced). Restart or reload the process that loaded\n"
        "  the package.\n";

    struct TrialFlags {
        std::string lock;
        std::string manifest;
        std::string bus;
        int runs = 3;
        int timeout_sec = 600;
        bool json = false;
    };

    bool read_text(const fs::path& path, std::string& out) {
        std::string error;
        return aura::pkg::read_binary(path, out, error);
    }

    // Same directory, then rename: a reader sees the old or the new bytes.
    bool write_atomic(const fs::path& path, const std::string& bytes) {
        const fs::path tmp = path.string() + std::format(".tmp{}", ::getpid());
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out)
                return false;
            out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            if (!out.flush())
                return false;
        }
        std::error_code ec;
        fs::rename(tmp, path, ec);
        if (ec) {
            fs::remove(tmp, ec);
            return false;
        }
        return true;
    }

    std::string json_str(std::string_view text) {
        std::string out;
        aura::evo::json_escape_into(out, text); // emits the surrounding quotes
        return out;
    }

    std::string lock_summary(const std::vector<LockedVersion>& before,
                             const std::vector<LockedVersion>& after) {
        std::string out;
        auto version_in = [](const std::vector<LockedVersion>& rows, const std::string& name) {
            for (const auto& row : rows)
                if (row.name == name)
                    return row.version;
            return std::string{};
        };
        for (const auto& row : after) {
            const std::string old = version_in(before, row.name);
            if (old == row.version)
                continue;
            out += std::format("{}{} {} -> {}", out.empty() ? "" : ", ", row.name,
                               old.empty() ? "(new)" : old, row.version);
        }
        for (const auto& row : before)
            if (version_in(after, row.name).empty())
                out += std::format("{}{} {} -> (removed)", out.empty() ? "" : ", ", row.name,
                                   row.version);
        return out.empty() ? std::string("(no version change)") : out;
    }

    // One replay command in a child: stdout and stderr go to log_path. Returns
    // the exit status, or -1 when it could not start or ran out of time.
    int run_child(const fs::path& project, const std::vector<std::string>& args,
                  const fs::path& log_path, int timeout_sec) {
        std::vector<char*> argv;
        argv.reserve(args.size() + 1);
        for (const auto& arg : args)
            argv.push_back(const_cast<char*>(arg.c_str()));
        argv.push_back(nullptr);
        const int log_fd =
            ::open(log_path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (log_fd < 0)
            return -1;
        const pid_t pid = ::fork();
        if (pid < 0) {
            ::close(log_fd);
            return -1;
        }
        if (pid == 0) {
            if (::chdir(project.c_str()) != 0)
                ::_exit(126);
            ::dup2(log_fd, STDOUT_FILENO);
            ::dup2(log_fd, STDERR_FILENO);
            // The replay must not append to the worldline it is judged on.
            ::setenv("AURA_EVO_LOG", "", 1);
            ::execv("/proc/self/exe", argv.data());
            ::_exit(::aura::scale::kOneTwentySeven);
        }
        ::close(log_fd);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_sec);
        int status = 0;
        while (true) {
            const pid_t done = ::waitpid(pid, &status, WNOHANG);
            if (done == pid)
                break;
            if (done < 0 && errno != EINTR)
                return -1;
            if (std::chrono::steady_clock::now() >= deadline) {
                ::kill(pid, SIGKILL);
                (void)::waitpid(pid, &status, 0);
                return -1;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(::aura::scale::kTwenty));
        }
        return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    }

    struct Arm {
        int passed = 0;
        int runs = 0;
        std::string first_failure;
    };

    Arm replay(const fs::path& project, const TrialFlags& flags, std::string_view tag,
               const fs::path& log_dir) {
        Arm arm;
        const fs::path log_path = log_dir / std::format("{}.log", tag);
        std::error_code ec;
        fs::remove(log_path, ec);
        for (int run = 0; run < flags.runs; ++run) {
            ++arm.runs;
            int rc = run_child(project, {"aura", "test", "--locked", "--quiet"}, log_path,
                               flags.timeout_sec);
            std::string what = "aura test";
            if (rc == 0 && !flags.bus.empty()) {
                rc = run_child(project, {"aura", "bus-repro", flags.bus}, log_path,
                               flags.timeout_sec);
                what = "aura bus-repro";
            }
            if (rc == 0) {
                ++arm.passed;
            } else if (arm.first_failure.empty()) {
                arm.first_failure = std::format("{} run {} exited {} (log {})", what, run + 1, rc,
                                                log_path.string());
            }
        }
        return arm;
    }

    fs::path evo_dir(const fs::path& project) {
        return project / ".aura" / "evo";
    }

    // The project's worldline, unless the operator named another (#4910).
    void use_project_log(const fs::path& project) {
        if (::aura::config::raw(::aura::config::Key::AURA_EVO_LOG) == nullptr) {
            ::setenv("AURA_EVO_LOG", (evo_dir(project) / "log.jsonl").c_str(), 1);
            ::aura::config::reload();
        }
    }

    // <sha256>.lock and the aura.toml it was resolved from, <sha256>.toml:
    // a lock is only valid together with its manifest.
    bool save_lock(const fs::path& project, const std::string& bytes, const std::string& manifest,
                   std::string& hex) {
        std::string error;
        if (!aura::pkg::sha256_string(bytes, hex, error))
            return false;
        std::error_code ec;
        const fs::path dir = evo_dir(project) / "locks";
        fs::create_directories(dir, ec);
        const fs::path path = dir / (hex + ".lock");
        const fs::path toml = dir / (hex + ".toml");
        if (!fs::exists(toml, ec) && !write_atomic(toml, manifest))
            return false;
        return fs::exists(path, ec) || write_atomic(path, bytes);
    }

    int usage(std::string_view text) {
        std::print(std::cerr, "{}", text);
        return 2;
    }

    // Puts the old lock (and manifest) back unless the trial kept the new
    // ones, also when the replay throws.
    class LockSwap {
    public:
        LockSwap(fs::path lock_path, std::string old_lock, fs::path manifest_path,
                 std::string old_manifest)
            : lock_path_(std::move(lock_path))
            , old_lock_(std::move(old_lock))
            , manifest_path_(std::move(manifest_path))
            , old_manifest_(std::move(old_manifest)) {}
        LockSwap(const LockSwap&) = delete;
        LockSwap& operator=(const LockSwap&) = delete;
        LockSwap(LockSwap&&) = delete;
        LockSwap& operator=(LockSwap&&) = delete;
        ~LockSwap() {
            if (keep_)
                return;
            (void)write_atomic(manifest_path_, old_manifest_);
            (void)write_atomic(lock_path_, old_lock_);
        }
        void keep() noexcept { keep_ = true; }

    private:
        fs::path lock_path_;
        std::string old_lock_;
        fs::path manifest_path_;
        std::string old_manifest_;
        bool keep_ = false;
    };

    int cmd_trial(const fs::path& project, int argc, char** argv) {
        TrialFlags flags;
        for (int i = 3; i < argc; ++i) {
            const std::string_view arg(argv[i]);
            auto value = [&](std::string_view flag) -> const char* {
                if (arg == flag && i + 1 < argc)
                    return argv[++i];
                return nullptr;
            };
            if (arg == "--json") {
                flags.json = true;
            } else if (const char* runs = value("--runs")) {
                flags.runs = std::atoi(runs);
            } else if (const char* manifest = value("--manifest")) {
                flags.manifest = fs::absolute(manifest).string();
            } else if (const char* bus = value("--bus")) {
                flags.bus = fs::absolute(bus).string();
            } else if (const char* timeout = value("--timeout")) {
                flags.timeout_sec = std::atoi(timeout);
            } else if (!arg.empty() && arg.front() != '-' && flags.lock.empty()) {
                flags.lock = fs::absolute(std::string(arg)).string();
            } else {
                return usage(kTrialUsage);
            }
        }
        if (flags.lock.empty() || flags.runs < 1 || flags.runs > ::aura::scale::kHundred ||
            flags.timeout_sec < 1)
            return usage(kTrialUsage);
        std::error_code ec;
        const fs::path lock_path = project / "aura.lock";
        if (fs::exists(project / "vendor" / "MANIFEST", ec)) {
            std::println(std::cerr, "error: vendor/MANIFEST pins packages ahead of aura.lock; "
                                    "remove vendor/, run the trial, then run aura vendor");
            return 1;
        }
        std::string old_bytes;
        std::string new_bytes;
        if (!read_text(lock_path, old_bytes)) {
            std::println(std::cerr, "error: {} is missing; pkg-trial upgrades an existing lock",
                         lock_path.string());
            return 1;
        }
        if (!read_text(flags.lock, new_bytes)) {
            std::println(std::cerr, "error: cannot read {}", flags.lock);
            return 1;
        }
        const fs::path manifest_path = project / "aura.toml";
        std::string old_manifest;
        std::string new_manifest;
        if (flags.manifest.empty()) {
            const fs::path beside = fs::path(flags.lock).parent_path() / "aura.toml";
            flags.manifest = fs::exists(beside, ec) ? beside.string() : manifest_path.string();
        }
        if (!read_text(manifest_path, old_manifest) || !read_text(flags.manifest, new_manifest)) {
            std::println(std::cerr, "error: cannot read {} or {}", manifest_path.string(),
                         flags.manifest);
            return 1;
        }
        std::string old_hex;
        std::string new_hex;
        if (!save_lock(project, old_bytes, old_manifest, old_hex) ||
            !save_lock(project, new_bytes, new_manifest, new_hex)) {
            std::println(std::cerr, "error: cannot save the locks under {}",
                         (evo_dir(project) / "locks").string());
            return 1;
        }
        // One trial at a time per project: the lock is swapped in place.
        const fs::path guard_path = evo_dir(project) / "pkg-trial.flock";
        const int guard_fd = ::open(guard_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
        if (guard_fd < 0 || ::flock(guard_fd, LOCK_EX | LOCK_NB) != 0) {
            std::println(std::cerr, "error: another pkg-trial is running in {}", project.string());
            if (guard_fd >= 0)
                ::close(guard_fd);
            return 1;
        }
        std::vector<LockedVersion> before;
        std::vector<LockedVersion> after;
        std::string error;
        (void)read_locked_versions(project, before, error);
        const fs::path log_dir = evo_dir(project) / "trial";
        fs::create_directories(log_dir, ec);
        {
            // The candidate's rows, read from a copy beside the trial logs.
            const fs::path peek = log_dir / "candidate-lock";
            fs::create_directories(peek, ec);
            if (write_atomic(peek / "aura.lock", new_bytes))
                (void)read_locked_versions(peek, after, error);
        }

        const auto start = std::chrono::steady_clock::now();
        const Arm baseline = replay(project, flags, "baseline", log_dir);
        Arm candidate;
        std::string decision = "ROLLBACK";
        std::string reason;
        {
            LockSwap swap(lock_path, old_bytes, manifest_path, old_manifest);
            if (baseline.passed != baseline.runs) {
                reason = "baseline failed under the current lock: " + baseline.first_failure;
            } else if (!write_atomic(manifest_path, new_manifest) ||
                       !write_atomic(lock_path, new_bytes)) {
                reason = "cannot write aura.toml or aura.lock";
            } else {
                candidate = replay(project, flags, "candidate", log_dir);
                if (candidate.passed == candidate.runs) {
                    decision = "KEEP";
                    reason = std::format("{}/{} candidate runs passed", candidate.passed,
                                         candidate.runs);
                    swap.keep();
                } else {
                    reason = std::format("{}/{} candidate runs passed; first failure: {}",
                                         candidate.passed, candidate.runs, candidate.first_failure);
                }
            }
        }
        if (decision == "KEEP")
            (void)write_atomic(evo_dir(project) / "locks" / "previous", old_hex + "\n");
        ::close(guard_fd);
        const double dur_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                .count();
        const std::string target = lock_summary(before, after);
        const std::string evidence =
            std::format("{{\"old_lock\":\"sha256:{}\",\"new_lock\":\"sha256:{}\",\"runs\":{},"
                        "\"baseline_passed\":{},\"candidate_passed\":{},\"candidate_runs\":{},"
                        "\"manifest_changed\":{},\"bus\":{}}}",
                        old_hex, new_hex, flags.runs, baseline.passed, candidate.passed,
                        candidate.runs, old_manifest == new_manifest ? "false" : "true",
                        flags.bus.empty() ? std::string("null") : json_str(flags.bus));
        use_project_log(project);
        aura::evo::Entry entry;
        entry.kind = "pkg-trial";
        entry.target = target;
        entry.decision = decision;
        entry.reason = reason;
        entry.evidence_json = evidence;
        entry.old_src = old_bytes;
        entry.new_src = new_bytes;
        entry.dur_ms = dur_ms;
        const std::string record = aura::evo::log_append(entry);
        if (flags.json) {
            std::println("{{\"command\":\"pkg-trial\",\"decision\":{},\"reason\":{},\"target\":{},"
                         "\"record\":{},\"evidence\":{}}}",
                         json_str(decision), json_str(reason), json_str(target), json_str(record),
                         evidence);
        } else {
            std::println("pkg-trial {}: {}", decision, target);
            std::println("  {}", reason);
            std::println("  old lock sha256:{}", old_hex);
            std::println("  new lock sha256:{}", new_hex);
            if (!record.empty())
                std::println("  evo record {}", record);
        }
        return decision == "KEEP" ? 0 : 1;
    }

    int cmd_rollback(const fs::path& project, int argc, char** argv) {
        std::string want;
        bool json = false;
        for (int i = 3; i < argc; ++i) {
            const std::string_view arg(argv[i]);
            if (arg == "--json")
                json = true;
            else if (!arg.empty() && arg.front() != '-' && want.empty())
                want = std::string(arg.starts_with("sha256:") ? arg.substr(7) : arg);
            else
                return usage(kRollbackUsage);
        }
        const fs::path dir = evo_dir(project) / "locks";
        if (want.empty()) {
            std::string previous;
            if (!read_text(dir / "previous", previous)) {
                std::println(std::cerr, "error: no kept pkg-trial to roll back in {}",
                             project.string());
                return 1;
            }
            want = aura::pkg::trim_copy(previous);
        }
        if (!aura::pkg::hex_digits(want, ::aura::scale::kBits64)) {
            std::println(std::cerr, "error: expected a 64-digit sha256, got '{}'", want);
            return 1;
        }
        std::string bytes;
        std::string manifest;
        std::string hex;
        std::string error;
        if (!read_text(dir / (want + ".lock"), bytes) ||
            !read_text(dir / (want + ".toml"), manifest) ||
            !aura::pkg::sha256_string(bytes, hex, error) || hex != want) {
            std::println(std::cerr, "error: saved lock sha256:{} is missing or does not match",
                         want);
            return 1;
        }
        const fs::path lock_path = project / "aura.lock";
        const fs::path manifest_path = project / "aura.toml";
        std::string current;
        std::string current_manifest;
        std::string current_hex;
        (void)read_text(lock_path, current);
        (void)read_text(manifest_path, current_manifest);
        (void)save_lock(project, current, current_manifest, current_hex);
        std::vector<LockedVersion> before;
        std::vector<LockedVersion> after;
        (void)read_locked_versions(project, before, error);
        if (!write_atomic(manifest_path, manifest) || !write_atomic(lock_path, bytes)) {
            std::println(std::cerr, "error: cannot write {}", lock_path.string());
            return 1;
        }
        (void)read_locked_versions(project, after, error);
        const std::string target = lock_summary(before, after);
        const std::string evidence = std::format(
            "{{\"old_lock\":\"sha256:{}\",\"new_lock\":\"sha256:{}\"}}", current_hex, hex);
        use_project_log(project);
        aura::evo::Entry entry;
        entry.kind = "pkg-rollback";
        entry.target = target;
        entry.decision = "KEEP";
        entry.reason = "switched aura.lock back; restart or reload the process that loaded it";
        entry.evidence_json = evidence;
        entry.old_src = current;
        entry.new_src = bytes;
        const std::string record = aura::evo::log_append(entry);
        if (json)
            std::println("{{\"command\":\"pkg-rollback\",\"target\":{},\"record\":{},"
                         "\"evidence\":{}}}",
                         json_str(target), json_str(record), evidence);
        else
            std::println("pkg-rollback: {}\n  aura.lock is sha256:{} again; restart or reload "
                         "the process that loaded it",
                         target, hex);
        return 0;
    }

} // namespace

int run_package_trial_command(const fs::path& project, int argc, char** argv) {
    const std::string_view sub = argc > 2 ? std::string_view(argv[2]) : std::string_view{};
    if (sub == "pkg-trial")
        return cmd_trial(project, argc, argv);
    if (sub == "pkg-rollback")
        return cmd_rollback(project, argc, argv);
    return usage(kTrialUsage);
}

} // namespace aura::cli
