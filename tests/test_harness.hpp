// test_harness.hpp — unified C++ test harness for Aura (#1960)
//
// Single recommended header for domain/, batch, pilot, and issue tests.
// Legacy alias: issue_test_harness.hpp (thin shim; prefer this file).
//
// Policy: tests/README.md · tests/domain/README.md · tests/STRATEGY.md (#1887)
//
// Features:
//   CHECK / EXPECT_*     — pass/fail counters (ASan-safe owned message string)
//   TEST / RUN_ALL_TESTS — optional registered cases
//   AURA_ISSUE_TEST     — bundle entry-point helper
//   AURA_ISSUE_BOOTSTRAP — CompilerService main scaffolding
//   run_pilot_tests()    — report counters (pilot-style mains)
//   aura_call_expr()     — engine:metrics / stats:get routing for demoted names
//   aura_href_expr()     — hash-ref wrapper with STRING keys via aura_call_expr
//   aura_query_prims_source() — concatenated query/stats TUs for source-cite
//   aura_cxx_string_has() — find across adjacent C++ string-literal splits
//   k_int_env()          — shared stress/fuzz env knobs
//   capture_stable_refs / validate_stable_refs — FlatAST white-box helpers
//   note_strategy_*      — hot-path / AI self-mod strategy stamps (#1887)
//
// Intentionally lightweight: no Google Test / Catch2.

#ifndef AURA_TEST_HARNESS_HPP
#define AURA_TEST_HARNESS_HPP

#include "compiler/typed_mutation_audit.h"
#include "test/test_strategy.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <iterator>
#include <print>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace aura::test {

// Issue #2818 / #3224 / #3414: cold-start AuditStrategy is Full, and
// unstamped depth-0 IR/JIT entry then returns commit-readiness-refused
// (`(+ 1 1)`, `(engine:metrics …)`, `(current-time-ms)`, …). Unit tests
// are Soft unless they apply_production_* / restore_cold_start themselves.
// Constructor runs at TU init for every binary that includes this header
// (custom main() included). Do not call apply_dev from CompilerService.
struct DevAuditTestBootstrap {
    DevAuditTestBootstrap() noexcept { aura::compiler::typed_audit::apply_dev_audit_defaults(); }
};
inline DevAuditTestBootstrap g_dev_audit_test_bootstrap{};

// Global pass/fail counters (legacy CHECK pattern). Initialized to 0.
inline int g_passed = 0;
inline int g_failed = 0;

// Issue #1887: strategy-driven hot-path / self-mod stamps (see tests/STRATEGY.md).
inline void note_strategy_scenario(strategy::HotPathScenario s, bool pass = true) noexcept {
    strategy::note_hotpath_scenario(s, pass);
}
inline void note_strategy_self_mod_loop(bool ok = true) noexcept {
    strategy::note_self_mod_loop(ok);
}
inline void note_strategy_profile(strategy::StrategyProfile p) noexcept {
    strategy::select_profile(p);
}

// Issue #1439 / #1449: build an Aura expression that evaluates a primitive or
// facade-only stats name. Mirrors ObservabilityPrims::is_legacy_stats_name —
// demoted dashboards route through (engine:metrics "…") / (stats:get "…").
// Multi-arg structural query:* stay bare.
inline std::string aura_call_expr(std::string_view name) {
    if (name.ends_with("-stats") || name.ends_with("-stats-hash") ||
        name.find("-stats-") != std::string_view::npos)
        return std::format("(engine:metrics \"{}\")", name);
    if (name.starts_with("query:")) {
        const auto rest = name.substr(6);
        // Keep in sync with is_legacy_stats_name demotion suffixes / names.
        if (rest.ends_with("-health") || rest.ends_with("-readiness") || rest.ends_with("-slo") ||
            rest.ends_with("-score") || rest.ends_with("-fidelity") ||
            rest.ends_with("-invariants") || rest.ends_with("-win") ||
            rest.ends_with("-contracts") || rest.ends_with("-stability") ||
            rest.ends_with("-snapshot") || rest.ends_with("-histogram") ||
            rest.ends_with("-effectiveness") || rest.ends_with("-available") ||
            rest.ends_with("-audit-log") || rest == "primitives-meta-catalog" ||
            rest == "primitive-metadata" || rest == "primitive-list-with-meta" ||
            rest == "primitives-meta" || rest == "primitives-by-category" ||
            rest == "orchestration-metrics" || rest == "edsl-readiness" ||
            rest == "production-health" || rest == "serve-health" ||
            rest == "code-as-data-production-health" || rest == "runtime-production-health" ||
            rest == "eda-production-readiness")
            return std::format("(engine:metrics \"{}\")", name);
    }
    if (name.starts_with("dirty:") ||
        (name.starts_with("render-") &&
         (name.ends_with("-samples") || name == "render-hotpath-depth" ||
          name.ends_with("-histogram"))))
        return std::format("(stats:get \"{}\")", name);
    return std::format("({})", name);
}

// Hash-ref a (possibly demoted) dashboard. STRING keys match FlatHashTable.
inline std::string aura_href_expr(std::string_view name, std::string_view key) {
    return std::format("(hash-ref {} \"{}\")", aura_call_expr(name), key);
}

// Read a repo-relative file (AURA_SOURCE_DIR, else cwd / ../ / ../../).
inline std::string aura_read_repo_file(std::string_view rel) {
#ifdef AURA_SOURCE_DIR
    const std::string abs = std::string(AURA_SOURCE_DIR) + "/" + std::string(rel);
    if (std::ifstream in{abs})
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
#endif
    for (const auto& p : {std::string(rel), std::string("../") + std::string(rel),
                          std::string("../../") + std::string(rel)}) {
        if (std::ifstream in{p})
            return std::string((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
    }
    return {};
}

// Resolve a repo-relative path (AURA_SOURCE_DIR, else cwd / ../ / ../../).
inline std::string aura_repo_path(std::string_view rel) {
#ifdef AURA_SOURCE_DIR
    {
        const std::string abs = std::string(AURA_SOURCE_DIR) + "/" + std::string(rel);
        if (std::filesystem::exists(abs))
            return abs;
    }
#endif
    for (const auto& p : {std::string(rel), std::string("../") + std::string(rel),
                          std::string("../../") + std::string(rel)}) {
        if (std::filesystem::exists(p))
            return p;
    }
    return std::string(rel);
}

// W1 #6147: shared file, repo-root, temp-dir and condition-wait scaffolding.
// Header-only inline implementations (zero runtime overhead beyond the I/O).
inline std::string read_file(std::string_view path) {
    return aura_read_repo_file(path);
}
inline std::string read_file(const std::string& path) {
    return aura_read_repo_file(path);
}
inline std::string read_file(const char* path) {
    return path != nullptr ? aura_read_repo_file(path) : std::string{};
}
inline std::string read_file(const std::filesystem::path& path) {
    return aura_read_repo_file(path.string());
}

inline bool write_file(std::string_view path, std::string_view content) {
    std::ofstream out{std::string(path), std::ios::binary | std::ios::trunc};
    if (!out)
        return false;
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    return out.good();
}

inline std::filesystem::path repo_root() {
    const auto build_py = aura_repo_path("build.py");
    std::error_code ec;
    const auto abs = std::filesystem::weakly_canonical(build_py, ec);
    if (!ec && !abs.empty())
        return abs.parent_path();
    return std::filesystem::current_path(ec);
}

inline std::string aura_binary_path() {
    if (const char* env = std::getenv("AURA_BIN"); env != nullptr && *env != '\0')
        return env;
    const auto candidate = repo_root() / "build" / "aura";
    std::error_code ec;
    if (std::filesystem::exists(candidate, ec))
        return candidate.string();
    return candidate.string();
}

// RAII temporary directory/file rooted under the system temp directory.
struct ScopedTempDir {
    std::filesystem::path path;
    explicit ScopedTempDir(std::string_view prefix = "aura-test-") {
        std::error_code ec;
        const auto base = std::filesystem::temp_directory_path(ec);
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        static std::atomic<std::uint64_t> counter{0};
        const auto seq = counter.fetch_add(1, std::memory_order_relaxed);
        path = (ec ? std::filesystem::path("/tmp") : base) /
               std::format("{}{}-{}", prefix, stamp, seq);
        std::filesystem::create_directories(path, ec);
    }
    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;
    ScopedTempDir(ScopedTempDir&& other) noexcept
        : path(std::move(other.path)) {
        other.path.clear();
    }
    ScopedTempDir& operator=(ScopedTempDir&& other) noexcept {
        if (this != &other) {
            cleanup();
            path = std::move(other.path);
            other.path.clear();
        }
        return *this;
    }
    ~ScopedTempDir() { cleanup(); }
    void cleanup() noexcept {
        if (!path.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
            path.clear();
        }
    }
};

struct ScopedTempFile {
    ScopedTempDir owner_;
    std::filesystem::path path;
    explicit ScopedTempFile(std::string_view prefix = "aura-test-", std::string_view content = {})
        : owner_(prefix)
        , path(owner_.path / "file") {
        write_file(path.string(), content);
    }
    ScopedTempFile(const ScopedTempFile&) = delete;
    ScopedTempFile& operator=(const ScopedTempFile&) = delete;
    ScopedTempFile(ScopedTempFile&&) = default;
    ScopedTempFile& operator=(ScopedTempFile&&) = default;
};

// Condition-wait primitive: poll a predicate until it becomes true or the
// timeout elapses. Timeouts scale up under sanitizer builds so fixed bounds
// stay stable without slowing the normal suite.
consteval bool aura_sanitizer_build() noexcept {
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__) || defined(__SANITIZE_UNDEFINED__)
    return true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) ||                         \
    __has_feature(undefined_behavior_sanitizer)
    return true;
#else
    return false;
#endif
#else
    return false;
#endif
}

constexpr std::chrono::milliseconds kDefaultWaitTimeout{5000};
constexpr std::chrono::milliseconds kDefaultPollInterval{5};
constexpr std::chrono::milliseconds kLongWaitTimeout{30000};

inline std::chrono::milliseconds scaled_timeout(std::chrono::milliseconds base) noexcept {
    return aura_sanitizer_build() ? base * 4 : base;
}

inline constexpr auto kPoll5ms = std::chrono::milliseconds(5);
inline constexpr auto kShortPause10ms = std::chrono::milliseconds(10);
inline constexpr auto kMediumPause20ms = std::chrono::milliseconds(20);
inline constexpr auto kLongPause50ms = std::chrono::milliseconds(50);
inline constexpr auto kSettlePause100ms = std::chrono::milliseconds(100);

template <class Rep, class Period>
inline void pause_for(std::chrono::duration<Rep, Period> duration) {
    std::this_thread::sleep_for(duration);
}

template <std::predicate<> Predicate>
bool wait_until(Predicate&& predicate,
                std::chrono::milliseconds timeout = scaled_timeout(kDefaultWaitTimeout),
                std::chrono::milliseconds poll = kDefaultPollInterval) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        if (predicate())
            return true;
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline)
            return false;
        const auto remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
        std::this_thread::sleep_for(std::min(poll, remaining));
    }
}

inline void wait_for_event(std::atomic<bool>& flag, bool expected = true,
                           std::chrono::milliseconds timeout = scaled_timeout(kDefaultWaitTimeout)) {
    (void)wait_until([&flag, expected] { return flag.load(std::memory_order_acquire) == expected; }, timeout);
}


inline bool aura_repo_file_exists(std::string_view rel) {
    const auto p = aura_repo_path(rel);
#ifdef AURA_SOURCE_DIR
    if (p == rel && !std::filesystem::exists(p)) {
        // aura_repo_path fell through to bare rel; still try SOURCE_DIR join.
        return std::filesystem::exists(std::string(AURA_SOURCE_DIR) + "/" + std::string(rel));
    }
#endif
    return std::filesystem::exists(p);
}

// Run `python3 <repo-rel-script> <args>` with cwd = repo root (Issue #3796 batch
// members run under build/ WORKING_DIRECTORY).
inline int aura_python_repo_script(std::string_view rel_script, std::string_view args = "") {
#ifdef AURA_SOURCE_DIR
    const std::string root = AURA_SOURCE_DIR;
#else
    const std::string root =
        aura_repo_path("build.py").ends_with("build.py")
            ? std::filesystem::path(aura_repo_path("build.py")).parent_path().string()
            : ".";
#endif
    const std::string cmd = std::string("cd \"") + root + "\" && python3 " +
                            std::string(rel_script) + (args.empty() ? "" : " ") +
                            std::string(args) + " > /dev/null 2>&1";
    return std::system(cmd.c_str());
}

// True if *needle* appears in *src*, or as adjacent C++ string literals
// (`"foo-"\n          "bar"` compiles to "foo-bar" but is split on disk).
// Skips // and /* */ comments so quotes inside comments cannot desync
// the scan (the naive collapse treated `"proof is pre-remap"` as a literal).
inline bool aura_cxx_string_has(std::string_view src, std::string_view needle) {
    if (needle.empty() || src.find(needle) != std::string_view::npos)
        return true;

    const auto skip_ws_and_comments = [&](std::size_t& i) {
        while (i < src.size()) {
            const char c = src[i];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v') {
                ++i;
                continue;
            }
            if (c == '/' && i + 1 < src.size() && src[i + 1] == '/') {
                i += 2;
                while (i < src.size() && src[i] != '\n')
                    ++i;
                continue;
            }
            if (c == '/' && i + 1 < src.size() && src[i + 1] == '*') {
                i += 2;
                while (i + 1 < src.size() && !(src[i] == '*' && src[i + 1] == '/'))
                    ++i;
                i = (i + 1 < src.size()) ? i + 2 : src.size();
                continue;
            }
            break;
        }
    };

    std::string run;
    run.reserve(256);
    for (std::size_t i = 0; i < src.size();) {
        skip_ws_and_comments(i);
        if (i >= src.size())
            break;
        if (src[i] == '"') {
            ++i;
            while (i < src.size() && src[i] != '"') {
                if (src[i] == '\\' && i + 1 < src.size()) {
                    run.push_back(src[i + 1]);
                    i += 2;
                } else {
                    run.push_back(src[i]);
                    ++i;
                }
            }
            if (i < src.size())
                ++i;
            continue;
        }
        if (src[i] == '\'') {
            ++i;
            while (i < src.size() && src[i] != '\'') {
                if (src[i] == '\\' && i + 1 < src.size())
                    i += 2;
                else
                    ++i;
            }
            if (i < src.size())
                ++i;
            if (run.find(needle) != std::string::npos)
                return true;
            run.clear();
            continue;
        }
        if (!run.empty()) {
            if (run.find(needle) != std::string::npos)
                return true;
            run.clear();
        }
        ++i;
    }
    return run.find(needle) != std::string::npos;
}

// Concatenated query / stats registration TUs for source-cite ACs.
// Schema keys moved out of evaluator_primitives_query.cpp (#1449 split).
inline std::string aura_query_prims_source() {
    return aura_read_repo_file("src/compiler/evaluator_primitives_query.cpp") +
           aura_read_repo_file("src/compiler/evaluator_primitives_query_type_stats.cpp") +
           aura_read_repo_file("src/compiler/evaluator_primitives_query_lifecycle.cpp") +
           aura_read_repo_file("src/compiler/evaluator_primitives_query_reflect.cpp") +
           aura_read_repo_file("src/compiler/evaluator_primitives_query_workspace.cpp") +
           aura_read_repo_file("src/compiler/evaluator_primitives_query_obs_mid.cpp") +
           aura_read_repo_file("src/compiler/evaluator_primitives_query_tail.cpp") +
           aura_read_repo_file("src/compiler/evaluator_primitives_query_defuse.cpp") +
           aura_read_repo_file("src/compiler/evaluator_primitives_obs_jit.cpp") +
           aura_read_repo_file("src/compiler/evaluator_primitives_obs_eval.cpp") +
           aura_read_repo_file("src/compiler/evaluator_primitives_observability.cpp");
}

// One registered test. Function pointer (not std::function) so module-unit
// TUs avoid <functional> conflicts with `import std`.
using TestFn = void (*)();
struct TestCase {
    const char* name;
    TestFn fn;
};

inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> r;
    return r;
}

inline int register_test(const char* name, TestFn fn) {
    registry().push_back(TestCase{name, fn});
    return 0;
}

// ── FlatAST StableNodeRef helpers (from issue_test_harness / #329) ──
// Header-only white-box helpers; no aura module imports required.

template <typename FlatT> auto capture_stable_refs(FlatT& flat, int count) {
    using RefT = decltype(flat.make_ref(typename FlatT::NodeId{0}));
    std::vector<RefT> refs;
    refs.reserve(static_cast<std::size_t>(count));
    for (int i = 0; i < count; ++i) {
        refs.push_back(flat.make_ref(typename FlatT::NodeId{static_cast<std::uint32_t>(i)}));
    }
    return refs;
}

struct RefStats {
    std::size_t still_valid = 0;
    std::size_t dangling = 0;
    [[nodiscard]] std::size_t total() const noexcept { return still_valid + dangling; }
    [[nodiscard]] double dangling_pct() const noexcept {
        return total() == 0 ? 0.0
                            : 100.0 * static_cast<double>(dangling) / static_cast<double>(total());
    }
};

template <typename FlatT, typename RefsT> RefStats validate_stable_refs(RefsT& refs, FlatT& flat) {
    RefStats stats;
    for (auto& ref : refs) {
        if (ref.is_valid_in(flat)) {
            stats.still_valid++;
        } else {
            stats.dangling++;
        }
    }
    return stats;
}

// Env-var knobs (shared names; no per-issue AURA_NNN_* prefixes).
//   AURA_STRESS_ITERS / AURA_STRESS_PARALLEL / AURA_RACE_ITERS /
//   AURA_FUZZ_ITERS / AURA_WARMUP_CALLS
[[nodiscard]] inline int k_int_env(const char* name, int default_value) noexcept {
    if (const char* v = std::getenv(name); v != nullptr && *v != '\0') {
        char* end = nullptr;
        const long parsed = std::strtol(v, &end, 10);
        if (end != v && parsed > 0 && parsed <= 1'000'000'000) {
            return static_cast<int>(parsed);
        }
    }
    return default_value;
}

// Issue #3480: brace-matched body of the lambda that starts at/after `after`.
//
// Fixed character windows rot: #4910's evolution-log wrapper grew add_mutate
// and slid the hold-budget anchors past a 25000-char budget, so the test
// asserted on an empty window. Comments and string/char literals are skipped
// while the capture list and the braced body are matched, so code growth
// cannot slide the window and a brace inside a literal cannot end it early.
[[nodiscard]] inline std::string aura_lambda_body_after(std::string_view src, std::size_t after) {
    const std::size_t size = src.size();
    std::size_t pos = after;
    constexpr std::size_t kNone = std::string_view::npos;

    auto skip_literal = [&](std::size_t at) -> std::size_t {
        const char quote = src[at];
        ++at;
        while (at < size) {
            if (src[at] == '\\') {
                at += 2;
                continue;
            }
            if (src[at] == quote)
                return at + 1;
            ++at;
        }
        return size;
    };
    auto skip_comment = [&](std::size_t at) -> std::size_t {
        if (at + 1 >= size)
            return at;
        if (src[at + 1] == '/') {
            const auto eol = src.find('\n', at + 2);
            return eol == kNone ? size : eol + 1;
        }
        if (src[at + 1] == '*') {
            const auto end = src.find("*/", at + 2);
            return end == kNone ? size : end + 2;
        }
        return at;
    };
    auto skip_trivia = [&]() {
        for (;;) {
            if (pos + 1 < size && src[pos] == '/' && (src[pos + 1] == '/' || src[pos + 1] == '*')) {
                pos = skip_comment(pos);
                continue;
            }
            if (pos < size && (src[pos] == '"' || src[pos] == '\'')) {
                pos = skip_literal(pos);
                continue;
            }
            return;
        }
    };
    auto find_open = [&](char want) -> std::size_t {
        while (pos < size) {
            skip_trivia();
            if (pos >= size)
                break;
            if (src[pos] == want)
                return pos;
            ++pos;
        }
        return kNone;
    };
    auto match = [&](char open, char close) -> std::size_t {
        int depth = 0;
        while (pos < size) {
            skip_trivia();
            if (pos >= size)
                break;
            if (src[pos] == open) {
                ++depth;
            } else if (src[pos] == close) {
                --depth;
                if (depth == 0)
                    return pos;
            }
            ++pos;
        }
        return kNone;
    };

    if (find_open('[') == kNone) // capture list
        return {};
    if (match('[', ']') == kNone)
        return {};
    ++pos;
    if (find_open('{') == kNone) // braced body
        return {};
    const std::size_t begin = pos;
    if (match('{', '}') == kNone)
        return {};
    return std::string(src.substr(begin, pos + 1 - begin));
}

// Issue #3480 follow-up: text from `after` through the end of the first brace
// block that opens at/after it. Function, struct/class and lambda bodies all
// end at that matching brace, so a presence/order assertion needs no byte
// budget and cannot rot when the body grows (#4332/#4385/#4910 did exactly
// that to the fixed substr windows).
[[nodiscard]] inline std::string aura_source_block_after(std::string_view src, std::size_t after) {
    const std::size_t size = src.size();
    std::size_t pos = after;
    constexpr std::size_t kNone = std::string_view::npos;

    auto skip_literal = [&](std::size_t at) -> std::size_t {
        const char quote = src[at];
        ++at;
        while (at < size) {
            if (src[at] == '\\') {
                at += 2;
                continue;
            }
            if (src[at] == quote)
                return at + 1;
            ++at;
        }
        return size;
    };
    auto skip_trivia = [&]() {
        for (;;) {
            if (pos + 1 < size && src[pos] == '/' && (src[pos + 1] == '/' || src[pos + 1] == '*')) {
                if (src[pos + 1] == '/') {
                    const auto eol = src.find('\n', pos + 2);
                    pos = eol == kNone ? size : eol + 1;
                } else {
                    const auto end = src.find("*/", pos + 2);
                    pos = end == kNone ? size : end + 2;
                }
                continue;
            }
            if (pos < size && (src[pos] == '"' || src[pos] == '\'')) {
                pos = skip_literal(pos);
                continue;
            }
            return;
        }
    };

    while (pos < size) {
        skip_trivia();
        if (pos >= size)
            return {};
        if (src[pos] == '{')
            break;
        ++pos;
    }
    const std::size_t begin = after;
    int depth = 0;
    while (pos < size) {
        skip_trivia();
        if (pos >= size)
            break;
        if (src[pos] == '{') {
            ++depth;
        } else if (src[pos] == '}') {
            --depth;
            if (depth == 0)
                return std::string(src.substr(begin, pos + 1 - begin));
        }
        ++pos;
    }
    return {};
}

} // namespace aura::test

// Shared file helper visible unqualified to legacy test TUs (W1 #6147).
using ::aura::test::read_file;

// ── CHECK / EXPECT macros ────────────────────────────────────
//
// Issue #226: store _check_msg as owning std::string so format_args
// never hold a dangling c_str() from a temporary (ASan UAF).
#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        const std::string _check_msg = (msg);                                                      \
        if (!(cond)) {                                                                             \
            std::println(std::cerr, "  FAIL: {} (line {})", _check_msg, __LINE__);                 \
            ++::aura::test::g_failed;                                                              \
        } else {                                                                                   \
            std::println("  PASS: {}", _check_msg);                                                \
            ++::aura::test::g_passed;                                                              \
        }                                                                                          \
    } while (0)

#define EXPECT_TRUE(cond) CHECK((cond), #cond)
#define EXPECT_FALSE(cond) CHECK(!(cond), "!(" #cond ")")
#define EXPECT_EQ(a, b) CHECK((a) == (b), #a " == " #b)
#define EXPECT_NE(a, b) CHECK((a) != (b), #a " != " #b)
#define EXPECT_LT(a, b) CHECK((a) < (b), #a " < " #b)
#define EXPECT_LE(a, b) CHECK((a) <= (b), #a " <= " #b)
#define EXPECT_GT(a, b) CHECK((a) > (b), #a " > " #b)
#define EXPECT_GE(a, b) CHECK((a) >= (b), #a " >= " #b)

// ── AURA_ISSUE_TEST — bundle entry-point helper ──
// Prefer domain suites (tests/README.md). Macro at FILE SCOPE only.
#define AURA_ISSUE_TEST(ISSUE_NUM, DESC, BODY)                                                     \
    extern "C" int aura_test_##ISSUE_NUM##_run() {                                                 \
        BODY return ::aura::test::g_failed > 0 ? 1 : 0;                                            \
    }

// ── TEST() registration ──────────────────────────────────────
#define TEST(test_name)                                                                            \
    static void test_name();                                                                       \
    static int test_name##_reg = ::aura::test::register_test(#test_name, test_name);               \
    static void test_name()

// ── RUN_ALL_TESTS / run_pilot_tests ──────────────────────────
inline int RUN_ALL_TESTS() {
    auto& reg = ::aura::test::registry();
    if (reg.empty()) {
        std::println("──────────────────────────────────────");
        std::println("Total: {} passed, {} failed", ::aura::test::g_passed, ::aura::test::g_failed);
        return ::aura::test::g_failed == 0 ? 0 : 1;
    }
    int passed = 0;
    int failed = 0;
    for (auto& tc : reg) {
        const int failed_before = ::aura::test::g_failed;
        tc.fn();
        const int new_fails = ::aura::test::g_failed - failed_before;
        if (new_fails == 0) {
            std::println("  PASS: {}", tc.name);
            ++passed;
        } else {
            std::println("  FAIL: {} ({} check(s) failed)", tc.name, new_fails);
            ++failed;
        }
    }
    std::println("════════════════════════════════════════");
    std::println("Total: {} passed, {} failed (across {} test cases)", passed, failed, reg.size());
    return failed == 0 ? 0 : 1;
}

// Pilot-style summary (same counters as CHECK). Prefer RUN_ALL_TESTS for
// registered TEST() cases; this remains for legacy pilot mains.
inline int run_pilot_tests() {
    std::println("\n--- Results ---");
    std::println("  PASSED: {}", ::aura::test::g_passed);
    std::println("  FAILED: {}", ::aura::test::g_failed);
    if (::aura::test::g_failed > 0) {
        std::println("  OVERALL: FAIL");
        return 1;
    }
    std::println("  OVERALL: PASS");
    return 0;
}

// Free-function aliases used by older TUs that call k_int_env unqualified.
using ::aura::test::k_int_env;

// Legacy namespace for StableNodeRef helpers (issue_test_harness callers).
namespace aura_test_harness {
using ::aura::test::capture_stable_refs;
using ::aura::test::RefStats;
using ::aura::test::validate_stable_refs;
} // namespace aura_test_harness

// Issue #881: AURA_ISSUE_BOOTSTRAP — CompilerService main scaffolding.
// Requires CompilerService visible in the TU (import / include before use).
#ifndef AURA_ISSUE_BOOTSTRAP
#define AURA_ISSUE_BOOTSTRAP(run_fn)                                                               \
    int main() {                                                                                   \
        aura::compiler::typed_audit::apply_dev_audit_defaults();                                   \
        aura::compiler::CompilerService cs;                                                        \
        run_fn(cs);                                                                                \
        return RUN_ALL_TESTS();                                                                    \
    }
#endif

#endif // AURA_TEST_HARNESS_HPP
