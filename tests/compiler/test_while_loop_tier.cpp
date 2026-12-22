// @category: unit
// @reason: Issue #6161 — hot top-level/fiber while loops enter the native
// tier, compile once, return exact state, and ineligible loops fall back with
// an observable reason.

#include "test_harness.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <print>
#include <sstream>
#include <string>

import std;

namespace {
std::string shell_quote(const std::filesystem::path& p) {
    std::string s = p.string();
    std::string out = "'";
    for (char c : s) {
        if (c == '\'')
            out += "'\\''";
        else
            out += c;
    }
    out += "'";
    return out;
}

std::filesystem::path find_aura_bin(char* argv0) {
    if (const char* env = std::getenv("AURA_BIN"); env != nullptr && *env != '\0')
        return std::filesystem::path(env);
    std::vector<std::filesystem::path> candidates;
    candidates.emplace_back("aura");
    candidates.emplace_back("build/aura");
    const std::filesystem::path self = std::filesystem::weakly_canonical(argv0);
    candidates.push_back(self.parent_path() / "aura");
    for (const auto& c : candidates) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(c, ec))
            return std::filesystem::weakly_canonical(c, ec);
    }
    return {};
}

std::string read_file(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

struct RunResult {
    int rc = -1;
    std::string out;
    std::string err;
};

RunResult run_aura(const std::filesystem::path& bin, const std::filesystem::path& prog,
                   std::string_view extra_env) {
    const auto dir = prog.parent_path();
    const auto out_path = dir / "out.txt";
    const auto err_path = dir / "err.txt";
    std::string cmd = "env " + std::string(extra_env) + " " + shell_quote(bin) + " " +
                      shell_quote(prog) + " > " + shell_quote(out_path) + " 2> " +
                      shell_quote(err_path);
    RunResult r;
    r.rc = std::system(cmd.c_str());
    r.out = read_file(out_path);
    r.err = read_file(err_path);
    return r;
}
} // namespace

int main(int argc, char** argv) {
    (void)argc;
    const auto bin = find_aura_bin(argv[0]);
    CHECK(!bin.empty(), "aura binary is available next to the test or in build/");
    if (bin.empty())
        return 1;

    const auto dir = std::filesystem::temp_directory_path() /
                     ("aura-while-tier-" +
                      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(dir);
    const auto eligible = dir / "eligible.aura";
    {
        std::ofstream f(eligible);
        f << "(define (id6161 x) x)\n"
             "(define seed6161 (id6161 1))\n"
             "(define n6161 2000)\n"
             "(define i6161 0)\n"
             "(define s6161 0)\n"
             "(while (< i6161 n6161)\n"
             "  (set! s6161 (+ s6161 i6161))\n"
             "  (set! i6161 (+ i6161 1)))\n"
             "(define (churn6161 n)\n"
             "  (let ((i 0) (acc (quote ())))\n"
             "    (while (< i n)\n"
             "      (set! acc (cons (cons i i) acc))\n"
             "      (set! i (+ i 1)))\n"
             "    (length acc)))\n"
             "(define f6161 (fiber:spawn (lambda () (churn6161 3000))))\n"
             "(define got6161 (fiber:join f6161))\n"
             "(define jm6161 (engine:metrics \"query:jit-stats-hash\"))\n"
             "(display (+ seed6161 s6161 got6161))\n"
             "(display \" \") (display (hash-ref jm6161 \"compiles\" 0)) (newline)\n";
    }
    const auto ineligible = dir / "ineligible.aura";
    {
        std::ofstream f(ineligible);
        f << "(define (inc6161 x) (car (cons (+ x 1) x)))\n"
             "(define i6161 0)\n"
             "(while (< i6161 2000)\n"
             "  (set! i6161 (inc6161 i6161)))\n"
             "(define jm6161 (engine:metrics \"query:jit-stats-hash\"))\n"
             "(display i6161) (display \" \") (display (hash-ref jm6161 \"compiles\" 0)) "
             "(newline)\n";
    }

    const auto env_on = "AURA_TIER_JIT=1 AURA_TIER_JIT_SYNC=1 AURA_TIER_JIT_TRACE=1";
    const auto on = run_aura(bin, eligible, env_on);
    CHECK(on.rc == 0, "eligible while probe exits 0");
    const auto sp = on.out.find(' ');
    CHECK(sp != std::string::npos && on.out.substr(0, sp) == "2002001",
          "top-level while and fiber while preserve exact result");
    const auto compiles = sp == std::string::npos ? 0 : std::atoi(on.out.c_str() + sp + 1);
    CHECK(compiles >= 1, "hot while loops report a JIT compile");
    CHECK(on.err.find("[tier4682] while") != std::string::npos,
          "while tier emits an observable trace line");
    CHECK(on.err.find("native call ok") != std::string::npos,
          "while tier reports native execution");

    const auto off = run_aura(bin, eligible, "AURA_TIER_JIT=0 AURA_TIER_JIT_TRACE=1");
    CHECK(off.rc == 0, "JIT-off while probe exits 0");
    CHECK(off.out.substr(0, sp) == "2002001", "JIT-off while result matches native");
    CHECK(off.err.find("native call ok") == std::string::npos,
          "JIT-off disables the while native tier");

    const auto inel = run_aura(bin, ineligible, env_on);
    CHECK(inel.rc == 0, "ineligible while probe exits 0");
    CHECK(inel.out.rfind("2000 0", 0) == 0,
          "ineligible while stays interpreted and does not count a compile");
    CHECK(inel.err.find("[tier4682] while") != std::string::npos &&
              inel.err.find("ineligible:") != std::string::npos,
          "ineligible while emits a colon-qualified reason");
    CHECK(inel.err.find("captured binding is not a supported value or mutable cell") !=
              std::string::npos,
          "ineligible while names the refusal reason");

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::println("test_while_loop_tier_6161: {}/{} passed", aura::test::g_passed,
                 aura::test::g_passed + aura::test::g_failed);
    return aura::test::g_failed == 0 ? 0 : 1;
}
