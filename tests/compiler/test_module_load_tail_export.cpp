// @category: unit
// @reason: Issue #2570 — module load must not drop trailing defines/exports;
//          fail-closed on mid-body error and nested require failure.
//
//   AC1: tail defines always export after require
//   AC2: mid-body unbound/error fails require; no half-loaded symbols
//   AC3: nested require of missing module fails outer load
//   AC4: source-cite + cmake + gate

#include "core/runtime_config.hh"
#include "test_harness.hpp"
#include "compiler/pipeline_policy.hh"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <print>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>

import std;
import aura.compiler.evaluator;
import aura.compiler.service;
import aura.compiler.value;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::types::as_bool;
using aura::compiler::types::as_float;
using aura::compiler::types::as_int;
using aura::compiler::types::is_bool;
using aura::compiler::types::is_error;
using aura::compiler::types::is_float;
using aura::compiler::types::is_int;
using aura::compiler::types::is_string;
using aura::test::g_failed;
using aura::test::g_passed;

static std::string read_file(const char* path) {
    for (const auto& p :
         {std::string(path), std::string("../") + path, std::string("../../") + path}) {
        std::ifstream in(p);
        if (!in)
            continue;
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }
    return {};
}

static bool write_mod(const std::string& dir, const std::string& name, const std::string& body) {
    std::filesystem::create_directories(dir);
    std::ofstream out(dir + "/" + name);
    if (!out)
        return false;
    out << body;
    return true;
}

static void ac1_tail_exports() {
    std::println("\n--- #2570 AC1: tail defines export ---");
    const std::string dir = "/tmp/aura_test_mod2570_ac1";
    CHECK(write_mod(dir, "tail.aura",
                    R"((export early:fn late:fn)
(define (early:fn) 1)
(define (f1 x) x)
(define (f2 x) x)
(define (f3 x) x)
(define (f4 x) x)
(define (f5 x) x)
(define (late:fn) 2)
)"),
          "write tail.aura");
    ::aura::config::test_setenv("AURA_PATH", dir.c_str(), 1);
    CompilerService cs;
    auto req = cs.eval("(require \"tail\" all:)");
    CHECK(req.has_value() && !(is_error(*req) && !is_string(*req)), "require succeeds");
    auto r1 = cs.eval("(early:fn)");
    CHECK(r1 && is_int(*r1) && as_int(*r1) == 1, "early:fn");
    auto r2 = cs.eval("(late:fn)");
    CHECK(r2 && is_int(*r2) && as_int(*r2) == 2, "AC1: late:fn tail export");
    ::aura::config::test_unsetenv("AURA_PATH");
}

static void ac2_mid_error_fail_closed() {
    std::println("\n--- #2570 AC2: mid-body error fails load ---");
    const std::string dir = "/tmp/aura_test_mod2570_ac2";
    CHECK(write_mod(dir, "partial.aura",
                    R"((export early:fn late:fn)
(define (early:fn) 1)
(define bad (no-such-xyz-2570 99))
(define (late:fn) 2)
)"),
          "write partial.aura");
    ::aura::config::test_setenv("AURA_PATH", dir.c_str(), 1);
    CompilerService cs;
    auto req = cs.eval("(require \"partial\" all:)");
    CHECK(req.has_value(), "require returns a value");
    CHECK(req && is_error(*req) && !is_string(*req), "AC2: require fails with error");
    auto early = cs.eval("(try (early:fn) (catch (e) #f))");
    // half-load must not inject early:fn
    CHECK(early && is_bool(*early) && !as_bool(*early), "AC2: early not injected");
    auto late = cs.eval("(try (late:fn) (catch (e) #f))");
    CHECK(late && is_bool(*late) && !as_bool(*late), "AC2: late not injected");
    ::aura::config::test_unsetenv("AURA_PATH");
}

static void ac3_nested_require_fail() {
    std::println("\n--- #2570 AC3: nested require failure fails outer ---");
    const std::string dir = "/tmp/aura_test_mod2570_ac3";
    CHECK(write_mod(dir, "outer.aura",
                    R"((export outer:ok outer:late)
(define (outer:ok) 1)
(require "missing-mod-2570" all:)
(define (outer:late) 2)
)"),
          "write outer.aura");
    ::aura::config::test_setenv("AURA_PATH", dir.c_str(), 1);
    CompilerService cs;
    auto req = cs.eval("(require \"outer\" all:)");
    CHECK(req.has_value() && is_error(*req) && !is_string(*req), "AC3: outer require fails");
    auto ok = cs.eval("(try (outer:ok) (catch (e) #f))");
    CHECK(ok && is_bool(*ok) && !as_bool(*ok), "AC3: no half-inject outer:ok");
    ::aura::config::test_unsetenv("AURA_PATH");
}

static void ac4_source_gate() {
    std::println("\n--- #2570 AC4: source-cite + gate ---");
    const auto loader = read_file("src/compiler/evaluator_module_loader.cpp");
    CHECK(loader.find("#2570") != std::string::npos, "AC4: module_loader cites #2570");
    CHECK(loader.find("fail-closed") != std::string::npos ||
              loader.find("fail_load") != std::string::npos,
          "AC4: fail-closed load");
    const auto flat = read_file("src/compiler/evaluator_eval_flat.cpp");
    CHECK(flat.find("#2570") != std::string::npos, "AC4: begin aborts on error");
    const auto mod = read_file("src/compiler/evaluator_primitives_module.cpp");
    CHECK(mod.find("#2570") != std::string::npos, "AC4: import surfaces error");
    const auto cmake = read_file("CMakeLists.txt");
    CHECK(cmake.find("test_module_load_tail_export") != std::string::npos, "AC4: cmake");
    const auto build = read_file("build.py");
    CHECK(!read_file("scripts/coverage/manifests/2570.json").empty(),
          "AC4: check script (manifest SSOT)");
    CHECK(!read_file("scripts/coverage/manifests/2570.json").empty(),
          "AC4: gate cmd (manifest SSOT)");
}

// Follow-up: multi-define (letrec) pre-allocates void cells; (define ceil ceil)
// must re-export the primitive, not fail void-export / leave uncallable.
// Also covers trunc prim registration used by std/math.
static void ac5_prim_reexport_math() {
    std::println("\n--- #2570 AC5: prim re-export + trunc + std/math ---");
    const std::string dir = "/tmp/aura_test_mod2570_ac5";
    CHECK(write_mod(dir, "reexport.aura",
                    R"((export floor ceil trunc round my-sq)
(define floor floor)
(define ceil ceil)
(define trunc trunc)
(define round round)
(define (my-sq x) (* x x))
)"),
          "write reexport.aura");
    ::aura::config::test_setenv("AURA_PATH", dir.c_str(), 1);
    CompilerService cs;
    auto req = cs.eval("(require \"reexport\" all:)");
    CHECK(req.has_value() && !(is_error(*req) && !is_string(*req)), "AC5: reexport require");
    auto c = cs.eval("(ceil 3.2)");
    const bool ceil_ok =
        c && ((is_int(*c) && as_int(*c) == 4) || (is_float(*c) && as_float(*c) == 4.0));
    CHECK(ceil_ok, "AC5: ceil re-export callable");
    auto t = cs.eval("(trunc 3.7)");
    CHECK(t && is_float(*t) && as_float(*t) == 3.0, "AC5: trunc → 3.0");
    auto sq = cs.eval("(my-sq 5)");
    CHECK(sq && is_int(*sq) && as_int(*sq) == 25, "AC5: non-prim define still works");
    ::aura::config::test_unsetenv("AURA_PATH");

    // std/math must load (was failing: export ceil/asin void; missing trunc).
    CompilerService cs2;
    auto math = cs2.eval("(begin (require \"std/math\" all:) (square 5))");
    CHECK(math && is_int(*math) && as_int(*math) == 25, "AC5: std/math square");
    auto asin0 = cs2.eval("(asin 0)");
    CHECK(asin0.has_value() && !(is_error(*asin0) && !is_string(*asin0)), "AC5: asin export");

    const auto math_cpp = read_file("src/compiler/evaluator_primitives_math.cpp");
    CHECK(math_cpp.find("\"trunc\"") != std::string::npos, "AC5: trunc registered in math prims");
    const auto flat = read_file("src/compiler/evaluator_eval_flat.cpp");
    CHECK(flat.find("void") != std::string::npos && flat.find("slot_for_name") != std::string::npos,
          "AC5: Variable void-cell→prim path");
}

static std::string aura_binary_4460() {
    if (const char* e = std::getenv("AURA_BIN")) {
        if (::access(e, X_OK) == 0)
            return e;
    }
    char buf[4096];
    const auto n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = '\0';
        std::string dir(buf);
        const auto slash = dir.rfind('/');
        if (slash != std::string::npos) {
            auto cand = dir.substr(0, slash + 1) + "aura";
            if (::access(cand.c_str(), X_OK) == 0)
                return cand;
        }
    }
    for (const char* c : {"./aura", "./build/aura", "../aura", "../build/aura"}) {
        if (::access(c, X_OK) == 0)
            return c;
    }
    return {};
}

static int count_sub(std::string_view hay, std::string_view needle) {
    int n = 0;
    if (needle.empty())
        return 0;
    for (std::size_t p = 0; (p = hay.find(needle, p)) != std::string_view::npos; p += needle.size())
        ++n;
    return n;
}

struct Cli4460 {
    int rc = -1;
    std::string out;
    std::string err;
};

// Issue #4750: the frozen-source entry (--load) is the face the suite and
// e2e harnesses spawn. It runs the same one-pass eval, so an error that
// escapes a top-level user call must be one located diagnostic + rc 1 there
// too - not the value formatter's <error> on stdout with rc 0.
static Cli4460 run_load_4750(const std::string& bin, const std::string& src,
                             const std::string& assignments) {
    Cli4460 r;
    const char* outp = "/tmp/aura-4750-out.txt";
    const char* errp = "/tmp/aura-4750-err.txt";
    std::string cmd = "timeout 15 env -u AURA_SANDBOX -u AURA_PIPELINE_STRICT -u AURA_PATH "
                      // Issue #4909: a file now stops at its first uncaught
                      // error; these cases pin the run-on contract (later
                      // forms run, every error is reported) --keep-going keeps.
                      "AURA_KEEP_GOING=1 " +
                      assignments + " '" + bin + "' --load '" + src + "' >'" + std::string(outp) +
                      "' 2>'" + std::string(errp) + "'";
    const int raw = std::system(cmd.c_str());
    r.rc = (raw != -1 && WIFEXITED(raw)) ? WEXITSTATUS(raw) : raw;
    {
        std::ifstream in(outp);
        r.out.assign(std::istreambuf_iterator<char>(in), {});
    }
    {
        std::ifstream in(errp);
        r.err.assign(std::istreambuf_iterator<char>(in), {});
    }
    return r;
}

static Cli4460 run_file_4460(const std::string& bin, const std::string& src,
                             const std::string& assignments) {
    Cli4460 r;
    const char* outp = "/tmp/aura-4460-out.txt";
    const char* errp = "/tmp/aura-4460-err.txt";
    // Options before NAME=VALUE. Soft face, isolated module path.
    std::string cmd = "timeout 15 env -u AURA_SANDBOX -u AURA_PIPELINE_STRICT -u AURA_PATH "
                      // Issue #4909: a file now stops at its first uncaught
                      // error; these cases pin the run-on contract (later
                      // forms run, every error is reported) --keep-going keeps.
                      "AURA_KEEP_GOING=1 " +
                      assignments + " '" + bin + "' '" + src + "' >'" + std::string(outp) +
                      "' 2>'" + std::string(errp) + "'";
    const int raw = std::system(cmd.c_str());
    r.rc = (raw != -1 && WIFEXITED(raw)) ? WEXITSTATUS(raw) : raw;
    {
        std::ifstream in(outp);
        r.out.assign(std::istreambuf_iterator<char>(in), {});
    }
    {
        std::ifstream in(errp);
        r.err.assign(std::istreambuf_iterator<char>(in), {});
    }
    return r;
}

// Issue #4460: a failed require is one located error, later forms run, exit 4.
// cs.eval still returns an error value so #2570 fail-closed stays a value.
static void ac4460_failed_require_continues() {
    std::println("\n--- #4460: failed require continues and exits 4 ---");
    CompilerService cs;
    auto api = cs.eval("(require \"nosuchmod-4460-api\" all:)");
    CHECK(api.has_value() && is_error(*api) && !is_string(*api),
          "4460: cs.eval require failure stays an error value");

    const auto loader = read_file("src/compiler/evaluator_module_loader.cpp");
    const auto flat = read_file("src/compiler/evaluator_eval_flat.cpp");
    const auto main_src = read_file("src/main.cpp");
    CHECK(loader.find("#4460") != std::string::npos, "4460: loader cite");
    CHECK(flat.find("#4460") != std::string::npos, "4460: require cite");
    CHECK(main_src.find("set_require_failure_is_diagnostic(true)") != std::string::npos,
          "4460: file mode arms the diagnostic");

    const auto bin = aura_binary_4460();
    CHECK(!bin.empty(), "4460: aura binary");
    if (bin.empty())
        return;

    const char* miss = "/tmp/aura-4460-miss.aura";
    {
        std::ofstream f(miss);
        f << "(display \"first\") (newline)\n";
        f << "(require \"nosuchmod-4460\" all:)\n";
        f << "(display \"second\") (newline)\n";
    }
    auto miss_run = run_file_4460(bin, miss, "AURA_SANDBOX=off AURA_PIPELINE_STRICT=0");
    CHECK(miss_run.rc == 4, "4460: missing module exits 4");
    CHECK(miss_run.out.find("first") != std::string::npos, "4460: form before require ran");
    CHECK(miss_run.out.find("second") != std::string::npos, "4460: form after require ran");
    CHECK(miss_run.out.find("<error>") == std::string::npos, "4460: no <error> on stdout");
    CHECK(count_sub(miss_run.err, "load_module_file:") == 0, "4460: no loader stderr");
    CHECK(count_sub(miss_run.err, "cannot resolve") == 1, "4460: reason reported once");
    CHECK(miss_run.err.find("nosuchmod-4460") != std::string::npos, "4460: module name reported");
    CHECK(miss_run.err.find("error:") != std::string::npos, "4460: located error line");

    const std::string dir = "/tmp/aura-4460-mods";
    CHECK(
        write_mod(dir, "badmod.aura", "(export good)\n(define (good x) (* 2 x))\n(define a 1 2)\n"),
        "4460: write badmod");
    CHECK(write_mod(dir, "good4460.aura", "(export good)\n(define (good x) (* 2 x))\n"),
          "4460: write good module");
    const char* bad = "/tmp/aura-4460-bad.aura";
    {
        std::ofstream f(bad);
        f << "(require \"badmod\" all:)\n";
        f << "(display \"before\") (newline)\n";
        f << "(display (good 21)) (newline)\n";
    }
    auto bad_run =
        run_file_4460(bin, bad, "AURA_SANDBOX=off AURA_PIPELINE_STRICT=0 AURA_PATH=" + dir);
    CHECK(bad_run.rc == 4, "4460: parse-error module exits 4");
    CHECK(bad_run.out.find("before") != std::string::npos, "4460: form after bad require ran");
    CHECK(bad_run.out.find("<error>") == std::string::npos, "4460: bad require no <error>");
    CHECK(count_sub(bad_run.err, "load_module_file:") == 0, "4460: parse failure no loader stderr");
    CHECK(count_sub(bad_run.err, "parse error") == 1, "4460: parse reason once");
    CHECK(bad_run.err.find("badmod") != std::string::npos, "4460: bad module name reported");

    const char* ok = "/tmp/aura-4460-ok.aura";
    {
        std::ofstream f(ok);
        f << "(require \"good4460\" all:)\n";
        f << "(display (good 21)) (newline)\n";
    }
    auto ok_run =
        run_file_4460(bin, ok, "AURA_SANDBOX=off AURA_PIPELINE_STRICT=0 AURA_PATH=" + dir);
    CHECK(ok_run.rc == 0, "4460: successful require still exits 0");
    CHECK(ok_run.out.find("42") != std::string::npos, "4460: successful require still binds");
}

// Issue #4465: a primitive error that escapes a top-level user call is one
// located diagnostic. Later forms run. Exit status is 1. cs.eval keeps the
// error value (#2570). Issue #4497: display/write of an uncaught error
// value names it on stderr and fails the run (vector-ref names the index
// and length).
static void ac4465_escaped_primitive_continues() {
    std::println("\n--- #4465: escaped primitive error is reported once ---");
    CompilerService cs;
    auto swallowed = cs.eval("(define (id x) x) (id (vector-ref (vector 1 2 3) 5))");
    CHECK(swallowed.has_value() && is_error(*swallowed) && !is_string(*swallowed),
          "4465: cs.eval keeps the error value");

    const auto flat = read_file("src/compiler/evaluator_eval_flat.cpp");
    CHECK(flat.find("#4465") != std::string::npos, "4465: cite");

    const auto bin = aura_binary_4460();
    CHECK(!bin.empty(), "4465: aura binary");
    if (bin.empty())
        return;

    const char* face = "AURA_SANDBOX=off AURA_PIPELINE_STRICT=0";
    auto check_escape = [&](const char* path, const char* body, const char* cause,
                            const char* tag) {
        {
            std::ofstream f(path);
            f << body;
        }
        auto run = run_file_4460(bin, path, face);
        if (run.rc != 1 || run.out.find("before") == std::string::npos ||
            run.out.find("after") == std::string::npos ||
            run.out.find("<error>") != std::string::npos || count_sub(run.err, cause) != 1) {
            std::println(std::cerr, "{} rc {} out [{}] err [{}]", tag, run.rc, run.out, run.err);
        }
        CHECK(run.rc == 1, std::string(tag) + " exits 1");
        CHECK(run.out.find("before") != std::string::npos, std::string(tag) + " ran before");
        CHECK(run.out.find("after") != std::string::npos, std::string(tag) + " ran after");
        CHECK(run.out.find("<error>") == std::string::npos, std::string(tag) + " no <error>");
        CHECK(count_sub(run.err, cause) == 1, std::string(tag) + " cause once");
        CHECK(run.err.find("error:") != std::string::npos, std::string(tag) + " located error");
    };

    check_escape("/tmp/aura-4465-id.aura",
                 "(define (id x) x)\n"
                 "(display \"before\")\n"
                 "(id (vector-ref (vector 1 2 3) 5))\n"
                 "(display \"after\")\n",
                 "vector-ref: index 5 out of range for vector of length 3", "4465: id");
    check_escape("/tmp/aura-4465-car.aura",
                 "(define (id x) x)\n"
                 "(display \"before\")\n"
                 "(id (car (quote ())))\n"
                 "(display \"after\")\n",
                 "car: not a pair", "4465: car");
    check_escape("/tmp/aura-4465-q.aura",
                 "(define (q v) (vector-ref v 9))\n"
                 "(display \"before\")\n"
                 "(q (vector 1 2))\n"
                 "(display \"after\")\n",
                 "vector-ref: index 9 out of range for vector of length 2", "4465: return");
    {
        std::ofstream f("/tmp/aura-4465-main.aura");
        f << "(define (id x) x)\n";
        f << "(define (main) (id (vector-ref (vector 1 2 3) 5)) (display \"inside-after\"))\n";
        f << "(display \"before\")\n";
        f << "(main)\n";
        f << "(display \"after\")\n";
    }
    auto main_run = run_file_4460(bin, "/tmp/aura-4465-main.aura", face);
    CHECK(main_run.rc == 1, "4465: main exits 1");
    CHECK(main_run.out.find("before") != std::string::npos, "4465: main ran before");
    CHECK(main_run.out.find("after") != std::string::npos, "4465: main ran after");
    CHECK(main_run.out.find("inside-after") == std::string::npos, "4465: body stops at the error");
    CHECK(main_run.out.find("<error>") == std::string::npos, "4465: main no <error>");
    CHECK(count_sub(main_run.err, "vector-ref: index 5 out of range for vector of length 3") == 1,
          "4465: main cause once");

    {
        std::ofstream f("/tmp/aura-4465-try.aura");
        f << "(define (id x) x)\n";
        f << "(display \"before\")\n";
        f << "(try (id (vector-ref (vector 1 2 3) 5)) (catch (e) (display \"caught\")))\n";
        f << "(display \"after\")\n";
    }
    auto try_run = run_file_4460(bin, "/tmp/aura-4465-try.aura", face);
    CHECK(try_run.rc == 0, "4465: try exits 0");
    CHECK(try_run.out.find("beforecaughtafter") != std::string::npos, "4465: try catches");
    CHECK(try_run.err.find("vector-ref:") == std::string::npos, "4465: try does not report");

    {
        std::ofstream f("/tmp/aura-4465-def.aura");
        f << "(define (id x) x)\n";
        f << "(define y (id (vector-ref (vector 1 2 3) 5)))\n";
        f << "(display \"after\")\n";
    }
    auto def_run = run_file_4460(bin, "/tmp/aura-4465-def.aura", face);
    // Issue #4909 supersedes the old "define-group is silent" contract: a
    // head-define whose RHS yields an error value reports it once and exits 1;
    // --keep-going (this harness) still runs the rest of the file.
    CHECK(def_run.rc == 1, "4465: define-group reports the error (rc=1)");
    CHECK(def_run.out == "after", "4465: define-group binds the error and continues");
    CHECK(count_sub(def_run.err, "vector-ref: index 5 out of range for vector of length 3") == 1,
          "4465: define-group reports the cause once");

    {
        std::ofstream f("/tmp/aura-4465-disp.aura");
        f << "(define (q v) (vector-ref v 9))\n";
        f << "(display \"before\")\n";
        f << "(display (q (vector 1 2)))\n";
        f << "(display \"after\")\n";
    }
    auto disp_run = run_file_4460(bin, "/tmp/aura-4465-disp.aura", face);
    // #4497: display of an error value names it on stderr (once) and fails
    // the run; stdout carries no payload (<unknown> is gone).
    CHECK(disp_run.rc == 1, "4465: display of an error exits 1 (#4497)");
    CHECK(disp_run.out == "beforeafter", "4465: display emits no payload");
    CHECK(count_sub(disp_run.err, "vector-ref: index 9 out of range for vector of length 2") == 1,
          "4465: display names the error once");

    {
        std::ofstream f("/tmp/aura-4465-bare.aura");
        f << "(display \"before\")\n";
        f << "(vector-ref (vector 1 2 3) 5)\n";
        f << "(display \"after\")\n";
    }
    auto bare_run = run_file_4460(bin, "/tmp/aura-4465-bare.aura", face);
    // Issue #4899 replaces #4465's "bare primitive still exits 0" contract:
    // a runtime error in statement position is a located diagnostic with a
    // non-zero exit, not a silently discarded error value. The direct file
    // face still runs the forms after it (#4460 resume).
    CHECK(bare_run.rc == 1, "4899: bare primitive reports (was #4465 exit 0)");
    CHECK(bare_run.out == "beforeafter", "4899: bare primitive still continues");
    CHECK(count_sub(bare_run.err, "vector-ref: index 5 out of range for vector of length 3") == 1,
          "4899: bare primitive names the cause once");

    // Issue #4750: the --load face (frozen snapshot; what the suite/e2e
    // harnesses spawn) must report the same escaped error as one located
    // diagnostic with a non-zero exit status. Before the fix it printed the
    // value formatter's <error> on stdout and exited 0 - every caller had to
    // grep stdout for <error>.
    {
        std::ofstream f("/tmp/aura-4750-load.aura");
        f << "(define (id x) x)\n";
        f << "(display \"before\")\n";
        f << "(id (vector-ref (vector 1 2 3) 5))\n";
        f << "(display \"after\")\n";
    }
    auto load_run = run_load_4750(bin, "/tmp/aura-4750-load.aura", face);
    if (load_run.rc != 1 || load_run.out.find("<error>") != std::string::npos ||
        count_sub(load_run.err, "vector-ref: index 5 out of range for vector of length 3") != 1) {
        std::println(std::cerr, "4750 --load rc {} out [{}] err [{}]", load_run.rc, load_run.out,
                     load_run.err);
    }
    CHECK(load_run.rc == 1, "4750: --load exits 1 on the escaped error");
    CHECK(load_run.out.find("before") != std::string::npos, "4750: --load ran the form before");
    CHECK(load_run.out.find("<error>") == std::string::npos, "4750: --load has no <error>");
    CHECK(count_sub(load_run.err, "vector-ref: index 5 out of range for vector of length 3") == 1,
          "4750: --load names the cause once");
    CHECK(load_run.err.find("error:") != std::string::npos,
          "4750: --load prints a located diagnostic");
}

// Issue #4467: a user procedure, lambda, or named let with the wrong
// number of arguments is an arity diagnostic at the call. Later forms
// run once. The default face does not return ().
static Cli4460 run_file_4467(const std::string& bin, const std::string& src,
                             const std::string& assignments) {
    Cli4460 r;
    const char* outp = "/tmp/aura-4467-out.txt";
    const char* errp = "/tmp/aura-4467-err.txt";
    std::string cmd = "timeout 15 env -u AURA_SANDBOX -u AURA_PIPELINE_STRICT -u AURA_PATH "
                      // Issue #4909: a file now stops at its first uncaught
                      // error; these cases pin the run-on contract (later
                      // forms run, every error is reported) --keep-going keeps.
                      "AURA_KEEP_GOING=1 " +
                      assignments + " '" + bin + "' '" + src + "' >'" + std::string(outp) +
                      "' 2>'" + std::string(errp) + "'";
    const int raw = std::system(cmd.c_str());
    r.rc = (raw != -1 && WIFEXITED(raw)) ? WEXITSTATUS(raw) : raw;
    {
        std::ifstream in(outp);
        r.out.assign(std::istreambuf_iterator<char>(in), {});
    }
    {
        std::ifstream in(errp);
        r.err.assign(std::istreambuf_iterator<char>(in), {});
    }
    return r;
}

static void ac4467_user_call_arity() {
    std::println("\n--- #4467: user call arity is reported at the call ---");
    const char* prev_sb = std::getenv("AURA_SANDBOX");
    const char* prev_st = std::getenv("AURA_PIPELINE_STRICT");
    const std::string saved_sb = prev_sb ? prev_sb : "";
    const std::string saved_st = prev_st ? prev_st : "";
    const bool had_sb = prev_sb != nullptr;
    const bool had_st = prev_st != nullptr;
    const auto prev_policy = aura::compiler::tree_walker_fallback_policy();
    struct RestoreFace {
        std::string sb;
        std::string st;
        bool had_sb;
        bool had_st;
        aura::compiler::TreeWalkerFallbackPolicy policy;
        ~RestoreFace() {
            if (had_sb)
                ::aura::config::test_setenv("AURA_SANDBOX", sb.c_str(), 1);
            else
                ::aura::config::test_unsetenv("AURA_SANDBOX");
            if (had_st)
                ::aura::config::test_setenv("AURA_PIPELINE_STRICT", st.c_str(), 1);
            else
                ::aura::config::test_unsetenv("AURA_PIPELINE_STRICT");
            aura::compiler::set_tree_walker_fallback_policy(policy);
        }
    } restore{saved_sb, saved_st, had_sb, had_st, prev_policy};

    auto face = [](const char* strict) {
        ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
        if (strict && *strict)
            ::aura::config::test_setenv("AURA_PIPELINE_STRICT", strict, 1);
        else
            ::aura::config::test_unsetenv("AURA_PIPELINE_STRICT");
        aura::compiler::apply_pipeline_strict_defaults(true);
    };
    auto expect_arity = [](const char* src, const char* phrase, const char* tag) {
        CompilerService cs;
        auto r = cs.eval(src);
        if (r || r.error().message.find(phrase) == std::string::npos ||
            r.error().format().find("arity mismatch") == std::string::npos) {
            std::println(std::cerr, "{} diag [{}]", tag, r ? std::string{} : r.error().format());
        }
        CHECK(!r, std::string(tag) + " is a diagnostic");
        CHECK(!r && r.error().message.find(phrase) != std::string::npos, std::string(tag));
        CHECK(!r && r.error().format().find("arity mismatch") != std::string::npos,
              std::string(tag) + " kind");
    };
    auto expect_int = [](const char* src, std::int64_t n, const char* tag) {
        CompilerService cs;
        auto r = cs.eval(src);
        if (!r || !is_int(*r) || as_int(*r) != n) {
            std::println(std::cerr, "{} got {}", tag,
                         r ? (is_int(*r) ? std::to_string(as_int(*r)) : std::string("non-int"))
                           : r.error().format());
        }
        CHECK(r && is_int(*r) && as_int(*r) == n, tag);
    };

    const char* faces[] = {"0", "force-soa"};
    for (const char* strict : faces) {
        face(strict);
        const std::string tag = std::string("4467 ") + strict;
        expect_arity("(define (g a b) (+ a b)) (g 1 2 3)", "g expects 2 arguments, got 3",
                     (tag + " too many").c_str());
        expect_arity("(define (g a b) b) (g 7)", "g expects 2 arguments, got 1",
                     (tag + " too few").c_str());
        expect_arity("((lambda (x) x) 1 2)", "lambda expects 1 argument, got 2",
                     (tag + " lambda many").c_str());
        expect_arity("((lambda (x y) y) 1)", "lambda expects 2 arguments, got 1",
                     (tag + " lambda few").c_str());
        expect_arity("(let loop ((a 1)) (loop a a))", "loop expects 1 argument, got 2",
                     (tag + " named many").c_str());
        expect_arity("(let loop ((a 1) (b 2)) (loop a))", "loop expects 2 arguments, got 1",
                     (tag + " named few").c_str());
        expect_arity("(define (f a b . rest) (+ a b)) (f 1)",
                     "f expects at least 2 arguments, got 1", (tag + " rest few").c_str());
        expect_int("(define (g a b) (+ a b)) (g 1 2)", 3, (tag + " exact").c_str());
        expect_int("(let ((k 10)) ((lambda (x) (+ k x)) 5))", 15, (tag + " capture").c_str());
        expect_int("(define (f a . rest) a) (f 1 2 3)", 1, (tag + " rest extra").c_str());
        expect_int("(define (f . rest) 7) (f)", 7, (tag + " rest zero").c_str());
        expect_int("(define (f . rest) 7) (f 1 2)", 7, (tag + " rest any").c_str());
        expect_int("(let loop ((n 3) (a 0)) (if (= n 0) a (loop (- n 1) (+ a 1))))", 3,
                   (tag + " named ok").c_str());
        expect_int("(+ 1 2 3)", 6, (tag + " prim").c_str());
        expect_int("(define (g a b) b) (try (g 1) (catch (e) 9))", 9, (tag + " try").c_str());
        expect_arity("(define (g a b) b) (display (g 1))", "g expects 2 arguments, got 1",
                     (tag + " display").c_str());
    }

    const auto flat = read_file("src/compiler/evaluator_eval_flat.cpp");
    const auto ir = read_file("src/compiler/ir_executor_impl.cpp");
    CHECK(flat.find("#4467") != std::string::npos, "4467: walker cite");
    CHECK(ir.find("#4467") != std::string::npos, "4467: ir cite");
    CHECK(flat.find("abort begin on first-class error") != std::string::npos,
          "4467: #2570 phrase stays");

    const auto bin = aura_binary_4460();
    CHECK(!bin.empty(), "4467: aura binary");
    if (bin.empty())
        return;

    const char* o1 = "/tmp/aura-4467-o1.aura";
    {
        std::ofstream f(o1);
        f << "(define (g a b) b)\n";
        f << "(display \"start\") (newline)\n";
        f << "(display (g 1)) (newline)\n";
        f << "(display \"after\") (newline)\n";
    }
    const char* o2 = "/tmp/aura-4467-o2.aura";
    {
        std::ofstream f(o2);
        f << "(define (g a b) (+ a b))\n";
        f << "(display (g 1 2 3)) (newline)\n";
        f << "(display ((lambda (x) x) 1 2)) (newline)\n";
        f << "(define (h a b) a)\n";
        f << "(display (h 7)) (newline)\n";
    }
    const char* ok = "/tmp/aura-4467-ok.aura";
    {
        std::ofstream f(ok);
        f << "(define (g a b) (+ a b))\n";
        f << "(display (g 4 5)) (newline)\n";
    }
    const char* file_faces[][2] = {
        {"soft", "AURA_SANDBOX=off AURA_PIPELINE_STRICT=0"},
        {"def", ""},
        {"sand", "AURA_SANDBOX=off"},
        {"soa", "AURA_SANDBOX=off AURA_PIPELINE_STRICT=force-soa"},
    };
    for (auto& ff : file_faces) {
        auto run = run_file_4467(bin, o1, ff[1]);
        if (run.rc != 1 || count_sub(run.out, "start") != 1 || count_sub(run.out, "after") != 1 ||
            run.out.find("()") != std::string::npos ||
            run.err.find("g expects 2 arguments, got 1") == std::string::npos ||
            run.err.find("unbound") != std::string::npos ||
            count_sub(run.err, "arity mismatch") < 1) {
            std::println(std::cerr, "4467 o1 {} rc {} out [{}] err [{}]", ff[0], run.rc, run.out,
                         run.err);
        }
        CHECK(run.rc == 1, std::string("4467 o1 ") + ff[0] + " exits 1");
        CHECK(count_sub(run.out, "start") == 1, std::string("4467 o1 ") + ff[0] + " start once");
        CHECK(count_sub(run.out, "after") == 1, std::string("4467 o1 ") + ff[0] + " after once");
        CHECK(run.out.find("()") == std::string::npos, std::string("4467 o1 ") + ff[0] + " no ()");
        CHECK(run.err.find("g expects 2 arguments, got 1") != std::string::npos,
              std::string("4467 o1 ") + ff[0] + " names g");
        CHECK(run.err.find("error:") != std::string::npos,
              std::string("4467 o1 ") + ff[0] + " located");
        CHECK(run.err.find("unbound") == std::string::npos,
              std::string("4467 o1 ") + ff[0] + " not unbound");

        auto bad = run_file_4467(bin, o2, ff[1]);
        const bool lambda_arity =
            bad.err.find("lambda expects 1 argument, got 2") != std::string::npos;
        const bool lambda_2213 =
            bad.err.find("tree-walker fallback forbidden") != std::string::npos;
        if (bad.rc != 1 || bad.out.find("3") != std::string::npos ||
            bad.out.find("7") != std::string::npos || bad.out.find("()") != std::string::npos ||
            bad.err.find("g expects 2 arguments, got 3") == std::string::npos ||
            bad.err.find("h expects 2 arguments, got 1") == std::string::npos ||
            (!lambda_arity && !lambda_2213)) {
            std::println(std::cerr, "4467 o2 {} rc {} out [{}] err [{}]", ff[0], bad.rc, bad.out,
                         bad.err);
        }
        CHECK(bad.rc == 1, std::string("4467 o2 ") + ff[0] + " exits 1");
        CHECK(bad.out.find("3") == std::string::npos, std::string("4467 o2 ") + ff[0] + " no 3");
        CHECK(bad.out.find("7") == std::string::npos, std::string("4467 o2 ") + ff[0] + " no 7");
        CHECK(bad.out.find("()") == std::string::npos, std::string("4467 o2 ") + ff[0] + " no ()");
        CHECK(bad.err.find("g expects 2 arguments, got 3") != std::string::npos,
              std::string("4467 o2 ") + ff[0] + " g");
        CHECK(bad.err.find("h expects 2 arguments, got 1") != std::string::npos,
              std::string("4467 o2 ") + ff[0] + " h");
        CHECK(lambda_arity || lambda_2213, std::string("4467 o2 ") + ff[0] + " lambda");
        // Sandbox-off with strict unset is the same Forbidden gate as the
        // default face (#2213). Only Soft and force-soa must name the lambda.
        if (std::string(ff[0]) == "soft" || std::string(ff[0]) == "soa")
            CHECK(lambda_arity, std::string("4467 o2 ") + ff[0] + " lambda arity");

        auto good = run_file_4467(bin, ok, ff[1]);
        if (good.rc != 0 || good.out.find("9") == std::string::npos) {
            std::println(std::cerr, "4467 ok {} rc {} out [{}] err [{}]", ff[0], good.rc, good.out,
                         good.err);
        }
        CHECK(good.rc == 0, std::string("4467 ok ") + ff[0] + " exits 0");
        CHECK(count_sub(good.out, "9") == 1, std::string("4467 ok ") + ff[0] + " prints once");
    }
}

// Issue #4471: later file-mode diagnostics use file lines, and a runtime
// error resumes after the top-level form that was executing.
static void ac4471_file_lines_and_resume() {
    std::println("\n--- #4471: file lines and resume after the executing form ---");
    const auto main_src = read_file("src/main.cpp");
    const auto flat = read_file("src/compiler/evaluator_eval_flat.cpp");
    CHECK(main_src.find("#4471") != std::string::npos, "4471: main cite");
    CHECK(flat.find("#4471") != std::string::npos, "4471: walker cite");
    CHECK(main_src.find("Issue #4355") != std::string::npos, "4471: #4355 resume note stays");

    const auto bin = aura_binary_4460();
    CHECK(!bin.empty(), "4471: aura binary");
    if (bin.empty())
        return;

    const char* face = "AURA_SANDBOX=off AURA_PIPELINE_STRICT=0";
    const char* lines_path = "/tmp/aura-4471-lines.aura";
    {
        std::ofstream f(lines_path);
        f << "(display \"one\")\n";
        f << "(newline)\n";
        f << "(foo 1)\n";
        f << "(display \"two\")\n";
        f << "(newline)\n";
        f << "\n";
        f << "\n";
        f << "(bar 2)\n";
        f << "(display \"three\")\n";
        f << "(newline)\n";
        f << "(baz 3)\n";
    }
    auto lines = run_file_4460(bin, lines_path, face);
    if (lines.rc != 1 || lines.out != "one\ntwo\nthree\n" ||
        count_sub(lines.err, "unbound variable: foo") != 1 ||
        count_sub(lines.err, "unbound variable: bar") != 1 ||
        count_sub(lines.err, "unbound variable: baz") != 1 ||
        lines.err.find(".aura:3:") == std::string::npos ||
        lines.err.find(".aura:8:") == std::string::npos ||
        lines.err.find(".aura:11:") == std::string::npos ||
        lines.err.find("(bar 2)") == std::string::npos ||
        lines.err.find("(baz 3)") == std::string::npos) {
        std::println(std::cerr, "4471 lines rc {} out [{}] err [{}]", lines.rc, lines.out,
                     lines.err);
    }
    // Issue #4916: file-mode diagnostics name the file ("x.aura:3:").
    CHECK(lines.rc == 4, "4471: later errors exit 4");
    CHECK(lines.out == "one\ntwo\nthree\n", "4471: one two three once");
    CHECK(count_sub(lines.err, "unbound variable: foo") == 1, "4471: foo once");
    CHECK(count_sub(lines.err, "unbound variable: bar") == 1, "4471: bar once");
    CHECK(count_sub(lines.err, "unbound variable: baz") == 1, "4471: baz once");
    CHECK(lines.err.find(".aura:3:") != std::string::npos, "4471: foo on line 3");
    CHECK(lines.err.find(".aura:8:") != std::string::npos, "4471: bar on line 8");
    CHECK(lines.err.find(".aura:11:") != std::string::npos, "4471: baz on line 11");
    CHECK(lines.err.find("(foo 1)") != std::string::npos, "4471: foo snippet");
    CHECK(lines.err.find("(bar 2)") != std::string::npos, "4471: bar snippet");
    CHECK(lines.err.find("(baz 3)") != std::string::npos, "4471: baz snippet");

    const char* span_path = "/tmp/aura-4471-span.aura";
    {
        std::ofstream f(span_path);
        f << "(foo 1)\n";
        f << "(begin\n";
        f << "  (bar))\n";
    }
    auto span = run_file_4460(bin, span_path, face);
    if (span.rc != 1 || count_sub(span.err, "unbound variable: bar") != 1 ||
        span.err.find(".aura:3:") == std::string::npos ||
        span.err.find("(bar)") == std::string::npos) {
        std::println(std::cerr, "4471 span rc {} out [{}] err [{}]", span.rc, span.out, span.err);
    }
    CHECK(span.rc == 4, "4471: multiline form exits 4");
    CHECK(count_sub(span.err, "unbound variable: foo") == 1, "4471: span foo once");
    CHECK(count_sub(span.err, "unbound variable: bar") == 1, "4471: span bar once");
    CHECK(span.err.find(".aura:3:") != std::string::npos, "4471: bar on file line 3");
    CHECK(span.err.find("(bar)") != std::string::npos, "4471: bar snippet keeps the line");

    const char* zork_path = "/tmp/aura-4471-zork.aura";
    {
        std::ofstream f(zork_path);
        f << "(display 1)\n";
        f << "(newline)\n";
        f << "(define (f) (zork))\n";
        f << "(display 2)\n";
        f << "(newline)\n";
        f << "(f)\n";
    }
    auto zork = run_file_4460(bin, zork_path, face);
    if (zork.rc != 1 || zork.out != "1\n2\n" ||
        count_sub(zork.err, "unbound variable: zork") != 1) {
        std::println(std::cerr, "4471 zork rc {} out [{}] err [{}]", zork.rc, zork.out, zork.err);
    }
    CHECK(zork.rc == 4, "4471: zork exits 4");
    CHECK(zork.out == "1\n2\n", "4471: 1 and 2 once");
    CHECK(count_sub(zork.err, "unbound variable: zork") == 1, "4471: zork once");
    CHECK(zork.err.find(".aura:3:") != std::string::npos, "4471: zork stays on the define");

    const char* after_path = "/tmp/aura-4471-after.aura";
    {
        std::ofstream f(after_path);
        f << "(display 1)\n";
        f << "(newline)\n";
        f << "(define (f) (zork))\n";
        f << "(display 2)\n";
        f << "(newline)\n";
        f << "(f)\n";
        f << "(display 3)\n";
        f << "(newline)\n";
    }
    auto after = run_file_4460(bin, after_path, face);
    if (after.rc != 1 || after.out != "1\n2\n3\n" ||
        count_sub(after.err, "unbound variable: zork") != 1) {
        std::println(std::cerr, "4471 after rc {} out [{}] err [{}]", after.rc, after.out,
                     after.err);
    }
    CHECK(after.rc == 4, "4471: form after the call exits 4");
    CHECK(after.out == "1\n2\n3\n", "4471: forms after the call run once");
    CHECK(count_sub(after.err, "unbound variable: zork") == 1, "4471: after does not re-call");
}

// Issue #4478: a top-level cannot-call must not re-run earlier forms, and a
// non-procedure apply must raise (not silently return the callee) on both
// pipeline faces.
static void ac4478_top_level_cannot_call() {
    std::println("\n--- #4478: top-level cannot-call resume + no silent apply ---");
    const auto bin = aura_binary_4460();
    CHECK(!bin.empty(), "4478: aura binary");
    if (bin.empty())
        return;

    const char* rerun_path = "/tmp/aura-4478-rerun.aura";
    {
        std::ofstream f(rerun_path);
        f << "(display \"one\")\n";
        f << "(newline)\n";
        f << "(define (f x) (+ x 1))\n";
        f << "(define z 0)\n";
        f << "(display (f (z 1)))\n";
    }
    const char* silent_path = "/tmp/aura-4478-silent.aura";
    {
        std::ofstream f(silent_path);
        f << "(define z 0)\n";
        f << "(5 5)\n";
        f << "(\"s\" 1)\n";
        f << "(z 5)\n";
    }
    // Same-pass (z 5): the issue's own repro shape — the call evaluates in
    // the same pass as the define, so both faces must name z.
    const char* zcall_path = "/tmp/aura-4478-zcall.aura";
    {
        std::ofstream f(zcall_path);
        f << "(define z 0)\n";
        f << "(z 5)\n";
    }
    const char* faces[][2] = {
        {"soft", "AURA_SANDBOX=off AURA_PIPELINE_STRICT=0"},
        {"strict", "AURA_SANDBOX=off AURA_PIPELINE_STRICT=1"},
    };
    for (auto& ff : faces) {
        // A: the located type error resumes after the executing form — the
        // display side effect must run exactly once, not once per pass.
        auto run = run_file_4460(bin, rerun_path, ff[1]);
        if (run.rc != 1 || count_sub(run.out, "one") != 1 ||
            run.err.find("cannot call: z") == std::string::npos) {
            std::println(std::cerr, "4478 rerun {} rc {} out [{}] err [{}]", ff[0], run.rc, run.out,
                         run.err);
        }
        CHECK(run.rc == 1, std::string("4478 rerun ") + ff[0] + " exits 1");
        CHECK(count_sub(run.out, "one") == 1,
              std::string("4478 rerun ") + ff[0] + " side effect once");
        CHECK(run.err.find("cannot call: z") != std::string::npos,
              std::string("4478 rerun ") + ff[0] + " names z");

        // B: (5 5) / ("s" 1) / (z 5) raise at top level — no self-result.
        // Each failing form reports once and the later forms still run (#4460).
        // On the strict face a resume-loop form that references an earlier
        // value define re-raises the pre-existing #2213 fallback refusal
        // (still an error, never a silent apply) — so strict pins >= 2 and
        // the same-pass zcall below pins the named z on both faces.
        auto silent = run_file_4460(bin, silent_path, ff[1]);
        if (silent.rc != 1 || !silent.out.empty() || count_sub(silent.err, "cannot call") < 2) {
            std::println(std::cerr, "4478 silent {} rc {} out [{}] err [{}]", ff[0], silent.rc,
                         silent.out, silent.err);
        }
        CHECK(silent.rc == 1, std::string("4478 silent ") + ff[0] + " exits 1");
        CHECK(silent.out.empty(), std::string("4478 silent ") + ff[0] + " no self-result");
        CHECK(count_sub(silent.err, "cannot call") >= 2,
              std::string("4478 silent ") + ff[0] + " literal applies raise");
        if (std::string(ff[0]) == "soft") {
            CHECK(count_sub(silent.err, "cannot call") == 3,
                  std::string("4478 silent ") + ff[0] + " every apply raises");
            CHECK(silent.err.find("cannot call: z") != std::string::npos,
                  std::string("4478 silent ") + ff[0] + " names z");
        }

        auto zcall = run_file_4460(bin, zcall_path, ff[1]);
        if (zcall.rc != 1 || zcall.err.find("cannot call: z") == std::string::npos) {
            std::println(std::cerr, "4478 zcall {} rc {} out [{}] err [{}]", ff[0], zcall.rc,
                         zcall.out, zcall.err);
        }
        CHECK(zcall.rc == 1, std::string("4478 zcall ") + ff[0] + " exits 1");
        CHECK(zcall.err.find("cannot call: z") != std::string::npos,
              std::string("4478 zcall ") + ff[0] + " names z");
    }
}

// Issue #6101 (v0.3.12 I3): Read-only shared ExportTable views + Copy-on-Shadow.
static void ac6101_export_table_views_and_shadow() {
    std::println("\n--- #6101: ExportTable views + Copy-on-Shadow + prefix + timing ---");
    const std::string dir = "/tmp/aura_test_mod6101";
    std::filesystem::remove_all(dir);
    CHECK(write_mod(dir, "base6101.aura",
                    R"((export val-a val-b get-a)
(define val-a 10)
(define val-b 20)
(define (get-a) val-a)
)"),
          "6101: write base6101.aura");
    CHECK(write_mod(dir, "mid6101.aura",
                    R"((require "base6101" all:)
(define mid-fn (lambda (x) (+ x val-a)))
)"),
          "6101: write mid6101.aura (no export)");
    CHECK(write_mod(dir, "shadow6101.aura",
                    R"((export local-a)
(require "base6101" all:)
(define (local-a) (let ((val-a 999)) val-a))
)"),
          "6101: write shadow6101.aura");

    ::aura::config::test_setenv("AURA_PATH", dir.c_str(), 1);
    {
        CompilerService cs;
        auto r_req = cs.eval("(require \"base6101\" all:)");
        CHECK(r_req.has_value() && !(is_error(*r_req) && !is_string(*r_req)),
              "6101: require base6101 all:");
        auto r_v1 = cs.eval("(+ val-a val-b)");
        CHECK(r_v1 && is_int(*r_v1) && as_int(*r_v1) == 30, "6101: view resolves val-a + val-b");

        // Local lexical shadow does not mutate shared ExportTable.
        auto r_sh = cs.eval("(begin (require \"shadow6101\" all:) (local-a))");
        CHECK(r_sh && is_int(*r_sh) && as_int(*r_sh) == 999, "6101: local shadow returns 999");
        auto r_orig = cs.eval("(get-a)");
        CHECK(r_orig && is_int(*r_orig) && as_int(*r_orig) == 10,
              "6101: shared ExportTable unmutated by local shadow");

        // Top-level redefine of imported cell matches per-binding injection semantics.
        auto r_def = cs.eval("(begin (define val-b 500) val-b)");
        CHECK(r_def && is_int(*r_def) && as_int(*r_def) == 500,
              "6101: top-level redefine updates imported binding");

        // Prefix require + no-export transitive rule (#5822).
        auto r_pref = cs.eval("(require \"mid6101\")");
        CHECK(r_pref.has_value() && !(is_error(*r_pref) && !is_string(*r_pref)),
              "6101: prefix require mid6101");
        auto r_mfn = cs.eval("(mid6101:mid-fn 5)");
        CHECK(r_mfn && is_int(*r_mfn) && as_int(*r_mfn) == 15,
              "6101: mid6101:mid-fn resolves via view");
        auto r_nobad = cs.eval("(try mid6101:val-a (catch (e) -1))");
        CHECK(r_nobad && is_int(*r_nobad) && as_int(*r_nobad) == -1,
              "6101: #5822 transitive import not double-prefixed");

        // set! on imported binding propagates identically to per-binding injection.
        auto r_set = cs.eval("(begin (set! val-a 777) (get-a))");
        CHECK(r_set && is_int(*r_set) && as_int(*r_set) == 777,
              "6101: set! on imported binding visible through view and module closure");
    }

    // [inj-timing] observability: emits views= and shadows=.
    const auto bin = aura_binary_4460();
    if (!bin.empty()) {
        const std::string cmd = "AURA_MOD_TIMING=1 AURA_PATH='" + dir + "' '" + bin +
                                "' -e '(begin (require \"base6101\" all:) (display val-a))'"
                                " >/tmp/aura-6101-out.txt 2>/tmp/aura-6101-err.txt";
        const int rc = std::system(cmd.c_str());
        CHECK(rc == 0, "6101: CLI with AURA_MOD_TIMING=1 exits 0");
        std::ifstream ein("/tmp/aura-6101-err.txt");
        const std::string err((std::istreambuf_iterator<char>(ein)), {});
        CHECK(err.find("[inj-timing]") != std::string::npos, "6101: [inj-timing] emitted");
        CHECK(err.find("views=") != std::string::npos, "6101: [inj-timing] reports views=");
        CHECK(err.find("shadows=") != std::string::npos, "6101: [inj-timing] reports shadows=");
    }

    ::aura::config::test_unsetenv("AURA_PATH");
    std::filesystem::remove_all(dir);
}


// Issue #6117: ExportViewIndex O(1) 扁平导出视图索引 — 语义、卸载回退、并发与 80 模块微基准
static void ac6117_export_view_index_semantics() {
    std::println("\n--- #6117: ExportViewIndex shadowing / detached / rebind / concurrency ---");

    // 1. 直接验证 Env 导出视图的 shadowing 顺序、前缀优先、传递视图与 gc_module detached 回退
    {
        using aura::compiler::Env;
        using aura::compiler::ExportEntry;
        using aura::compiler::ExportTable;
        using aura::compiler::ExportTableView;
        using aura::compiler::types::make_int;

        auto make_tbl = [](const std::string& mod_path,
                           std::initializer_list<std::pair<std::string, std::int64_t>> kvs) {
            auto tbl = std::make_shared<ExportTable>();
            tbl->module_path = mod_path;
            for (const auto& [k, v] : kvs) {
                const std::size_t idx = tbl->entries.size();
                tbl->entries.push_back(ExportEntry{k, make_int(v), mod_path, false});
                tbl->index.emplace(tbl->entries.back().name, idx);
            }
            return tbl;
        };

        auto tbl_a = make_tbl("mod_a", {{"shared", 10}, {"only_a", 100}});
        auto tbl_b = make_tbl("mod_b", {{"shared", 20}, {"only_b", 200}, {"p:x", 99}, {"x", 42}});
        auto tbl_t = make_tbl("mod_trans", {{"trans_v", 300}, {"shared", 5}});
        auto tbl_c = make_tbl("mod_c", {{"only_c", 400}});
        tbl_c->transitive_views.push_back(ExportTableView{tbl_t, ""});

        Env env;
        env.mount_export_view(ExportTableView{tbl_a, ""});
        env.mount_export_view(ExportTableView{tbl_b, "p:"});
        env.mount_export_view(ExportTableView{tbl_c, "c:"});

        // c 的 transitive_views 含 shared=5，c 在 b 之后挂载，因此 shared 应解析为 5
        auto v_shared = env.lookup_export_views("shared");
        CHECK(v_shared && is_int(*v_shared) && as_int(*v_shared) == 5,
              "6117: later mounted view's transitive_views shadows earlier view");
        auto v_only_a = env.lookup_export_views("only_a");
        CHECK(v_only_a && is_int(*v_only_a) && as_int(*v_only_a) == 100,
              "6117: early view symbol resolves");
        auto v_only_c = env.lookup_export_views("c:only_c");
        CHECK(v_only_c && is_int(*v_only_c) && as_int(*v_only_c) == 400,
              "6117: prefixed symbol resolves");
        auto v_trans = env.lookup_export_views("trans_v");
        CHECK(v_trans && is_int(*v_trans) && as_int(*v_trans) == 300,
              "6117: transitive symbol resolves");
        // 同视图前缀冲突：p:x 应命中带前缀的 x(42) 而非未加前缀的 p:x(99)
        auto v_px = env.lookup_export_views("p:x");
        CHECK(v_px && is_int(*v_px) && as_int(*v_px) == 42,
              "6117: prefixed lookup takes precedence over literal prefixed entry name");
        CHECK(!env.lookup_export_views("no_such_symbol_6117").has_value(),
              "6117: missing symbol returns nullopt");

        // 卸载 tbl_t（gc_module detached=true）后，shared 应回退到 tbl_b(20)，trans_v 应消失
        tbl_t->detached.store(true, std::memory_order_release);
        auto v_shared_after_t = env.lookup_export_views("shared");
        CHECK(v_shared_after_t && is_int(*v_shared_after_t) && as_int(*v_shared_after_t) == 20,
              "6117: detached transitive table falls back to shadowed tbl_b");
        CHECK(!env.lookup_export_views("trans_v").has_value(),
              "6117: detached-only symbol becomes nullopt");

        // 再卸载 tbl_b 后，shared 应继续回退到 tbl_a(10)
        tbl_b->detached.store(true, std::memory_order_release);
        auto v_shared_after_b = env.lookup_export_views("shared");
        CHECK(v_shared_after_b && is_int(*v_shared_after_b) && as_int(*v_shared_after_b) == 10,
              "6117: detached tbl_b falls back to tbl_a");

        // 重新挂载 tbl_a 移至末尾
        env.mount_export_view(ExportTableView{tbl_a, ""});
        auto v_remount = env.lookup_export_views("only_a");
        CHECK(v_remount && is_int(*v_remount) && as_int(*v_remount) == 100,
              "6117: remount preserves resolution after index invalidation");
    }

    // 1b. 卸载「持有传递视图的父模块」：父表 detached 后其传递视图也必须不可见
    // （原 export_view_lookup_entry 在父表 detached 时直接返回 nullptr，不查 transitive_views）。
    {
        using aura::compiler::Env;
        using aura::compiler::ExportEntry;
        using aura::compiler::ExportTable;
        using aura::compiler::ExportTableView;
        using aura::compiler::types::make_int;

        auto make_tbl = [](const std::string& mod_path,
                           std::initializer_list<std::pair<std::string, std::int64_t>> kvs) {
            auto tbl = std::make_shared<ExportTable>();
            tbl->module_path = mod_path;
            for (const auto& [k, v] : kvs) {
                const std::size_t idx = tbl->entries.size();
                tbl->entries.push_back(ExportEntry{k, make_int(v), mod_path, false});
                tbl->index.emplace(tbl->entries.back().name, idx);
            }
            return tbl;
        };
        auto base = make_tbl("pd_base", {{"base_only", 7}, {"shared_pd", 1}});
        auto low = make_tbl("pd_low", {{"shared_pd", 2}});
        auto parent = make_tbl("pd_parent", {{"parent_own", 3}});
        parent->transitive_views.push_back(ExportTableView{base, ""});

        Env env;
        env.mount_export_view(ExportTableView{low, ""});
        env.mount_export_view(ExportTableView{parent, "q:"});
        auto b0 = env.lookup_export_views("base_only");
        CHECK(b0 && is_int(*b0) && as_int(*b0) == 7,
              "6117: transitive symbol visible through live parent");
        auto s0 = env.lookup_export_views("shared_pd");
        CHECK(s0 && is_int(*s0) && as_int(*s0) == 1,
              "6117: live parent transitive shadows lower view");

        parent->detached.store(true, std::memory_order_release);
        CHECK(!env.lookup_export_views("base_only").has_value(),
              "6117: detached parent hides its transitive symbols");
        CHECK(env.lookup_export_views_entry("base_only") == nullptr,
              "6117: detached parent hides its transitive symbols (entry)");
        CHECK(!env.lookup_export_views("parent_own").has_value(),
              "6117: detached parent hides its own symbols");
        auto s1 = env.lookup_export_views("shared_pd");
        CHECK(s1 && is_int(*s1) && as_int(*s1) == 2,
              "6117: detached parent falls back to lower view");
    }

    // 2. 多线程并发查找 80 个导出视图（覆盖首次惰性构建竞争与高频并发读）
    {
        using aura::compiler::Env;
        using aura::compiler::ExportEntry;
        using aura::compiler::ExportTable;
        using aura::compiler::ExportTableView;
        using aura::compiler::types::make_int;

        Env shared_env;
        std::vector<std::shared_ptr<ExportTable>> tables;
        tables.reserve(80);
        for (int m = 0; m < 80; ++m) {
            auto tbl = std::make_shared<ExportTable>();
            tbl->module_path = "mod_" + std::to_string(m);
            for (int e = 0; e < 30; ++e) {
                std::string name = "m" + std::to_string(m) + "_fn_" + std::to_string(e);
                const std::size_t idx = tbl->entries.size();
                tbl->entries.push_back(
                    ExportEntry{name, make_int(m * 1000 + e), tbl->module_path, false});
                tbl->index.emplace(tbl->entries.back().name, idx);
            }
            if (m >= 5 && (m % 4 == 0)) {
                for (int t = 1; t <= 5; ++t) {
                    tbl->transitive_views.push_back(
                        ExportTableView{tables[static_cast<std::size_t>(m - t)], ""});
                }
            }
            tables.push_back(tbl);
            shared_env.mount_export_view(ExportTableView{tbl, "m" + std::to_string(m) + ":"});
        }

        std::atomic<int> failures{0};
        constexpr int kThreads = 8;
        std::vector<std::thread> workers;
        workers.reserve(kThreads);
        for (int tid = 0; tid < kThreads; ++tid) {
            workers.emplace_back([&, tid]() {
                for (int i = 0; i < 10000; ++i) {
                    const int m = (tid * 13 + i) % 80;
                    const int e = (i * 7) % 30;
                    const std::string k1 = "m" + std::to_string(m) + "_fn_" + std::to_string(e);
                    const auto r1 = shared_env.lookup_export_views(k1);
                    if (!r1 || !is_int(*r1) || as_int(*r1) != m * 1000 + e) {
                        failures.fetch_add(1, std::memory_order_relaxed);
                        return;
                    }
                    const std::string k2 = "m" + std::to_string(m) + ":" + k1;
                    const auto r2 = shared_env.lookup_export_views(k2);
                    if (!r2 || !is_int(*r2) || as_int(*r2) != m * 1000 + e) {
                        failures.fetch_add(1, std::memory_order_relaxed);
                        return;
                    }
                    if (shared_env.lookup_export_views("absent_key_6117").has_value()) {
                        failures.fetch_add(1, std::memory_order_relaxed);
                        return;
                    }
                }
            });
        }
        for (auto& w : workers)
            w.join();
        CHECK(failures.load() == 0,
              "6117: 8-thread concurrent lookup across 80 views has 0 errors");
    }

    // 3. 端到端多模块 + mutate:rebind + 多 fiber 并发调用验证
    {
        const std::string dir = "/tmp/aura_test_mod6117";
        std::filesystem::remove_all(dir);
        CHECK(write_mod(dir, "m6117_a.aura", "(define (shared-val) 10)\n(define (only-a) 101)\n"),
              "6117: write m6117_a.aura");
        CHECK(write_mod(dir, "m6117_b.aura", "(define (shared-val) 20)\n(define (only-b) 202)\n"),
              "6117: write m6117_b.aura");

        ::aura::config::test_setenv("AURA_PATH", dir.c_str(), 1);
        CompilerService cs;
        auto r1 = cs.eval("(begin (require \"m6117_a\" all:) (shared-val))");
        CHECK(r1 && is_int(*r1) && as_int(*r1) == 10, "6117: require m6117_a -> shared-val=10");
        auto r2 = cs.eval("(begin (require \"m6117_b\" all:) (shared-val))");
        CHECK(r2 && is_int(*r2) && as_int(*r2) == 20, "6117: require m6117_b -> shared-val=20");
        auto r3 = cs.eval("(begin (require \"m6117_a\" all:) (shared-val))");
        CHECK(r3 && is_int(*r3) && as_int(*r3) == 10,
              "6117: re-require m6117_a moves view to end -> shared-val=10");

        // mutate:rebind 修改引用导出视图的函数体后立即可见
        auto r_def = cs.eval("(define (caller-6117) (+ (only-a) (only-b)))");
        CHECK(r_def.has_value(), "6117: define caller-6117");
        auto r_before = cs.eval("(caller-6117)");
        CHECK(r_before && is_int(*r_before) && as_int(*r_before) == 303,
              "6117: caller-6117 returns 303 before rebind");
        auto r_rebind = cs.eval("(mutate:rebind \"caller-6117\" \"(define (caller-6117) (+ "
                                "(only-a) (only-b) (shared-val)))\" \"test\")");
        CHECK(r_rebind.has_value() && !is_error(*r_rebind), "6117: mutate:rebind succeeds");
        auto r_after = cs.eval("(caller-6117)");
        CHECK(r_after && is_int(*r_after) && as_int(*r_after) == 313,
              "6117: caller-6117 returns 313 after rebind");

        // 多 fiber 并发访问跨模块导出视图
        auto r_fib = cs.eval(R"((begin
            (define f1 (fiber:spawn (lambda () (+ (only-a) (only-b) (shared-val)))))
            (define f2 (fiber:spawn (lambda () (+ (only-a) (only-b) (shared-val)))))
            (define f3 (fiber:spawn (lambda () (+ (only-a) (only-b) (shared-val)))))
            (define f4 (fiber:spawn (lambda () (+ (only-a) (only-b) (shared-val)))))
            (+ (fiber:join f1) (fiber:join f2) (fiber:join f3) (fiber:join f4))))");
        CHECK(r_fib && is_int(*r_fib) && as_int(*r_fib) == 313 * 4,
              "6117: concurrent fibers resolve export views consistently");

        ::aura::config::test_unsetenv("AURA_PATH");
        std::filesystem::remove_all(dir);
    }
}

static void ac6117_bench_80_modules() {
    std::println("\n--- #6117: 80-module ExportView lookup microbenchmark ---");
    using aura::compiler::Env;
    using aura::compiler::ExportEntry;
    using aura::compiler::ExportTable;
    using aura::compiler::ExportTableView;
    using aura::compiler::types::make_int;

    // Bench A: 直接测量 80 模块（每模块 30 导出 + 传递视图）上的 200,000 次
    // lookup_export_views_entry
    Env env;
    std::vector<std::shared_ptr<ExportTable>> tables;
    tables.reserve(80);
    for (int m = 0; m < 80; ++m) {
        auto tbl = std::make_shared<ExportTable>();
        tbl->module_path = "bench_mod_" + std::to_string(m);
        for (int e = 0; e < 30; ++e) {
            std::string name = "bm" + std::to_string(m) + "_sym_" + std::to_string(e);
            const std::size_t idx = tbl->entries.size();
            tbl->entries.push_back(
                ExportEntry{name, make_int(m * 100 + e), tbl->module_path, false});
            tbl->index.emplace(tbl->entries.back().name, idx);
        }
        if (m >= 8 && (m % 2 == 0)) {
            for (int t = 1; t <= 8; ++t) {
                tbl->transitive_views.push_back(
                    ExportTableView{tables[static_cast<std::size_t>(m - t)], ""});
            }
        }
        tables.push_back(tbl);
        env.mount_export_view(ExportTableView{tbl, "bm" + std::to_string(m) + ":"});
    }

    const std::array<std::string, 5> queries = {
        "bm0_sym_0",        // 最早加载模块命中（最差线性扫描）
        "bm40_sym_15",      // 中间模块命中
        "bm79_sym_29",      // 最新模块命中
        "bm0:bm0_sym_0",    // 带前缀最早模块命中
        "nonexistent_6117", // 未命中（全扫最差情况）
    };
    // 预热一次
    for (const auto& q : queries)
        (void)env.lookup_export_views_entry(q);

    constexpr int kIters = 40000; // 40000 * 5 = 200,000 次查找
    std::int64_t sink = 0;
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < kIters; ++i) {
        for (const auto& q : queries) {
            if (const auto* e = env.lookup_export_views_entry(q))
                sink += as_int(e->value);
        }
    }
    const auto t1 = std::chrono::steady_clock::now();
    const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    const double ns_per_op = (ms * 1e6) / static_cast<double>(kIters * 5);
    std::println("[bench-6117] Env::lookup_export_views_entry (80 mods, 200k ops): {:.2f} ms "
                 "({:.1f} ns/op, sink={})",
                 ms, ns_per_op, sink);
    CHECK(sink > 0, "6117: bench A sink non-zero");

    // Bench B: 80 个真实 .aura 模块端到端解释器跨模块调用
    const std::string dir = "/tmp/aura_bench_6117";
    std::filesystem::remove_all(dir);
    bool wrote_all = true;
    for (int m = 0; m < 80; ++m) {
        std::string body;
        for (int f = 0; f < 10; ++f) {
            body += "(define (m" + std::to_string(m) + "_fn" + std::to_string(f) + " x) (+ x " +
                    std::to_string(m + f) + "))\n";
        }
        if (!write_mod(dir, "bm" + std::to_string(m) + ".aura", body))
            wrote_all = false;
    }
    CHECK(wrote_all, "6117: write 80 bench modules");
    ::aura::config::test_setenv("AURA_PATH", dir.c_str(), 1);
    {
        CompilerService cs;
        std::string reqs = "(begin ";
        for (int m = 0; m < 80; ++m)
            reqs += "(require \"bm" + std::to_string(m) + "\") ";
        reqs += "0)";
        const auto rt0 = std::chrono::steady_clock::now();
        auto r_req = cs.eval(reqs);
        const auto rt1 = std::chrono::steady_clock::now();
        CHECK(r_req && is_int(*r_req) && as_int(*r_req) == 0, "6117: require 80 modules succeeds");
        const double load_ms = std::chrono::duration<double, std::milli>(rt1 - rt0).count();

        const auto et0 = std::chrono::steady_clock::now();
        auto r_run = cs.eval(R"((let loop ((i 0) (acc 0))
            (if (>= i 2000)
                acc
                (loop (+ i 1) (+ acc (bm0:m0_fn0 1) (bm40:m40_fn5 1) (bm79:m79_fn9 1))))))");
        const auto et1 = std::chrono::steady_clock::now();
        CHECK(r_run && is_int(*r_run) && as_int(*r_run) > 0, "6117: 80-module eval loop succeeds");
        const double eval_ms = std::chrono::duration<double, std::milli>(et1 - et0).count();
        std::println("[bench-6117] 80-mod end-to-end: load={:.2f} ms, 6000 cross-mod calls={:.2f} "
                     "ms ({:.2f} us/call)",
                     load_ms, eval_ms, (eval_ms * 1000.0) / 6000.0);
    }
    ::aura::config::test_unsetenv("AURA_PATH");
    std::filesystem::remove_all(dir);
}

// Issue #6124: ExportViewIndex 卸载重建、增量追加发布、has_mounted_export_view O(1) 与传递视图去重
static void ac6124_export_view_index_optimizations() {
    std::println(
        "\n--- #6124: ExportViewIndex detach rebuild / incremental append / require dedup ---");
    using aura::compiler::Env;
    using aura::compiler::ExportEntry;
    using aura::compiler::ExportTable;
    using aura::compiler::ExportTableView;
    using aura::compiler::ExportViewIndex;
    using aura::compiler::types::make_int;

    auto make_tbl = [](const std::string& path,
                       std::initializer_list<std::pair<std::string, std::int64_t>> items) {
        auto tbl = std::make_shared<ExportTable>();
        tbl->module_path = path;
        for (const auto& [name, val] : items) {
            const std::size_t idx = tbl->entries.size();
            tbl->entries.push_back(ExportEntry{name, make_int(val), path, false});
            tbl->index.emplace(tbl->entries.back().name, idx);
        }
        return tbl;
    };

    // 1. 卸载后首次 DetachedFallback 触发重建并释放 kept_tables_ 对旧表的强引用
    {
        Env env;
        auto tbl_low = make_tbl("m6124_low", {{"shared", 1}, {"only_low", 10}});
        auto tbl_hi = make_tbl("m6124_hi", {{"shared", 2}, {"only_hi", 20}});
        env.mount_export_view(ExportTableView{tbl_low, ""});
        env.mount_export_view(ExportTableView{tbl_hi, "hi:"});

        auto v0 = env.lookup_export_views("shared");
        CHECK(v0 && is_int(*v0) && as_int(*v0) == 2, "6124: initial lookup hits upper view");
        {
            auto snap_before = env.snapshot_export_view_index_if_built();
            CHECK(snap_before != nullptr && snap_before->kept_table_count() == 2,
                  "6124: snapshot before detach keeps both tables");
        }
        CHECK(tbl_hi.use_count() == 3,
              "6124: tbl_hi refcount is 3 (local + export_views_ + kept_tables_)");

        tbl_hi->detached.store(true, std::memory_order_release);
        auto v1 = env.lookup_export_views("shared");
        CHECK(v1 && is_int(*v1) && as_int(*v1) == 1,
              "6124: first lookup after detach triggers rebuild and hits lower view");
        CHECK(tbl_hi.use_count() == 2,
              "6124: detached tbl_hi dropped from ExportViewIndex::kept_tables_");
        {
            auto snap_after = env.snapshot_export_view_index_if_built();
            CHECK(snap_after != nullptr && snap_after->kept_table_count() == 1,
                  "6124: rebuilt snapshot keeps only live table");
            CHECK(snap_after->lookup("only_hi").status() == ExportViewIndex::LookupStatus::Miss,
                  "6124: subsequent lookup of detached symbol is O(1) Miss (not DetachedFallback)");
            CHECK(snap_after->lookup("shared").status() == ExportViewIndex::LookupStatus::Hit,
                  "6124: subsequent lookup of shadowed symbol is O(1) Hit on lower table");
        }
    }

    // 2. 交替 mount_export_view + lookup 增量发布、超负载退化重建与重复挂载覆盖
    {
        Env env;
        auto tbl0 = make_tbl("m6124_0", {{"k0", 10}, {"dup", 100}});
        auto tbl1 = make_tbl("m6124_1", {{"dup", 101}});
        env.mount_export_view(ExportTableView{tbl0, "p0:"});
        CHECK(env.has_mounted_export_view(tbl0.get(), "p0:"),
              "6124: has_mounted_export_view O(1) hit");
        CHECK(!env.has_mounted_export_view(tbl0.get(), "other:"),
              "6124: has_mounted_export_view O(1) miss on different prefix");

        auto init = env.lookup_export_views("dup");
        CHECK(init && is_int(*init) && as_int(*init) == 100, "6124: tbl0 initial lookup");
        auto snap0 = env.snapshot_export_view_index_if_built();
        CHECK(snap0 != nullptr && snap0->slot_capacity() == 16,
              "6124: initial index built with capacity 16");

        // 首次挂载 tbl1 且负载未超 0.5：走不可变副本增量追加发布
        env.mount_export_view(ExportTableView{tbl1, "p1:"});
        auto snap1 = env.snapshot_export_view_index_if_built();
        CHECK(snap1 != nullptr && snap1 != snap0 && snap1->slot_capacity() == 16,
              "6124: incremental append publishes new immutable index without invalidation");
        CHECK(snap0->lookup("dup").status() == ExportViewIndex::LookupStatus::Hit &&
                  as_int(snap0->lookup("dup").entry()->value) == 100,
              "6124: old snapshot remains immutable after incremental append");
        auto v_dup = env.lookup_export_views("dup");
        auto v_p0 = env.lookup_export_views("p0:k0");
        auto v_p1 = env.lookup_export_views("p1:dup");
        CHECK(v_dup && as_int(*v_dup) == 101 && v_p0 && as_int(*v_p0) == 10 && v_p1 &&
                  as_int(*v_p1) == 101,
              "6124: incremental append preserves shadowing and prefixed keys");

        // 超过 0.5 负载触发失效并在下次查找时扩容重建
        auto tbl2 = make_tbl("m6124_2", {{"a", 1}, {"b", 2}, {"c", 3}, {"d", 4}, {"e", 5}});
        env.mount_export_view(ExportTableView{tbl2, ""});
        CHECK(env.snapshot_export_view_index_if_built() == nullptr,
              "6124: exceeding 0.5 load factor falls back to invalidation for capacity growth");
        auto v_e = env.lookup_export_views("e");
        auto snap2 = env.snapshot_export_view_index_if_built();
        CHECK(v_e && as_int(*v_e) == 5 && snap2 != nullptr && snap2->slot_capacity() >= 32,
              "6124: rebuilt index grows capacity and serves all keys");

        // 重复挂载同一 (table, prefix)：走重建并提升优先级至末尾
        env.mount_export_view(ExportTableView{tbl0, "p0:"});
        CHECK(env.snapshot_export_view_index_if_built() == nullptr,
              "6124: remounting existing (table, prefix) invalidates for priority rebuild");
        auto v_remount = env.lookup_export_views("dup");
        CHECK(v_remount && as_int(*v_remount) == 100, "6124: remounted tbl0 shadows tbl1");

        env.clear_export_views();
        CHECK(!env.has_mounted_export_view(tbl0.get(), "p0:"),
              "6124: clear_export_views clears mounted_export_view_keys_");
    }

    // 3. 端到端前缀告警与菱形传递视图 O(N) 去重优先级验证
    {
        const std::string dir = "/tmp/aura_test_mod6124";
        std::filesystem::remove_all(dir);
        CHECK(write_mod(dir, "base_a.aura", "(define (shared6124) 1)\n(define (only_a) 11)\n"),
              "6124: write base_a");
        CHECK(write_mod(dir, "base_b.aura", "(define (shared6124) 2)\n(define (only_b) 22)\n"),
              "6124: write base_b");
        CHECK(write_mod(dir, "mid1.aura", "(require \"base_a\" all:)\n(require \"base_b\" all:)\n"),
              "6124: write mid1");
        CHECK(write_mod(dir, "mid2.aura", "(require \"mid1\" all:)\n(require \"base_a\" all:)\n"),
              "6124: write mid2");

        ::aura::config::test_setenv("AURA_PATH", dir.c_str(), 1);
        CompilerService cs;
        auto r1 = cs.eval("(begin (require \"mid2\" all:) (list (shared6124) (only_a) (only_b)))");
        CHECK(r1.has_value() && !is_error(*r1), "6124: diamond transitive require succeeds");
        auto r_shared = cs.eval("(shared6124)");
        CHECK(r_shared && is_int(*r_shared) && as_int(*r_shared) == 1,
              "6124: O(N) transitive dedup keeps last occurrence priority (base_a after mid1)");
        auto r_pref =
            cs.eval("(begin (import \"base_b\" \"bb:\") (+ (bb:shared6124) (bb:only_b)))");
        CHECK(r_pref && is_int(*r_pref) && as_int(*r_pref) == 24,
              "6124: prefixed require with overwrite check succeeds");
        ::aura::config::test_unsetenv("AURA_PATH");
        std::filesystem::remove_all(dir);
    }
}

} // namespace

int run_test_module_load_tail_export() {
    std::println("=== Issue #2570: module load tail export / fail-closed ===");
    ac1_tail_exports();
    ac2_mid_error_fail_closed();
    ac3_nested_require_fail();
    ac4_source_gate();
    ac5_prim_reexport_math();
    ac4460_failed_require_continues();
    ac4465_escaped_primitive_continues();
    ac4467_user_call_arity();
    ac4471_file_lines_and_resume();
    ac4478_top_level_cannot_call();
    ac6101_export_table_views_and_shadow();
    ac6117_export_view_index_semantics();
    ac6117_bench_80_modules();
    ac6124_export_view_index_optimizations();
    std::println("\n=== #2570: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_module_load_tail_export();
}
#endif
