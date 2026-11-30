// @category: unit
// @reason: Issue #2116 — hard-fail dual-path desync in materialize_call_env
// + GCEnvWalkFn (no half-consistent EnvFrame in production default Hard).
//
// Policy:
//   Hard (default, mode=0): materialize returns empty Env; GC walk skips
//     desynced frame; dual_path_desync_hard_fail_total / gc_walk_skipped bump.
//   Soft (mode=1): legacy continue; dual_path_desync_soft_continue_total.
//
//   AC1: inject desync → hard path; metric++; materialize bindings empty
//   AC2: walk_env_frame_roots skips desynced frame (hard)
//   AC3: Soft mode continues; Hard default restored
//   AC4: query:envframe-dualpath-policy-stats schema-2116
//   AC5: src wiring + inject helper

#include "test_harness.hpp"

#include "compiler/observability_metrics.h"

#include <cstdint>
#include <fstream>
#include <print>
#include <string>
#include <string_view>
#include <vector>

import std;
import aura.core.ast;
import aura.compiler.service;
import aura.compiler.evaluator;
import aura.compiler.value;

namespace {

using aura::ast::StringPool;
using aura::compiler::Closure;
using aura::compiler::CompilerMetrics;
using aura::compiler::CompilerService;
using aura::compiler::Env;
using aura::compiler::EnvId;
using aura::compiler::Evaluator;
using aura::compiler::NULL_ENV_ID;
using aura::compiler::types::as_int;
using aura::compiler::types::is_int;
using aura::compiler::types::make_int;
using aura::test::g_failed;
using aura::test::g_passed;

static std::int64_t href(CompilerService& cs, std::string_view key) {
    auto r = cs.eval(std::format(
        "(hash-ref (engine:metrics \"query:envframe-dualpath-policy-stats\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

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

static CompilerMetrics* metrics_of(Evaluator& ev) {
    return static_cast<CompilerMetrics*>(ev.compiler_metrics());
}

static void ac1_hard_materialize() {
    std::println("\n--- AC1: inject desync → hard materialize path ---");
    Evaluator::reset_envframe_dual_path_desync_mode_for_test();
    CHECK(Evaluator::envframe_dual_path_desync_is_hard(), "Hard default");

    CompilerService cs;
    auto& ev = cs.evaluator();
    auto* m = metrics_of(ev);
    CHECK(m != nullptr, "metrics wired");

    const EnvId id = ev.alloc_env_frame();
    CHECK(id != NULL_ENV_ID, "alloc frame");
    // Empty frame is dual-path consistent (both paths empty).
    CHECK(ev.env_frame(id).ensure_dual_path_consistent(), "baseline consistent");

    // inject pushes only bindings_ → length desync vs bindings_symid_
    ev.inject_envframe_dual_path_desync_for_test(id);
    CHECK(!ev.env_frame(id).ensure_dual_path_consistent(), "inject desyncs");

    const auto hard0 = m->dual_path_desync_hard_fail_total.load();
    const auto panic0 = m->envframe_desync_panic_count_total.load();

    Closure cl;
    cl.env_id = id;
    cl.bridge_epoch = ev.current_bridge_epoch(); // avoid bridge-stale path
    auto ne = ev.materialize_call_env(cl);

    CHECK(ne.bindings().empty(), "hard path: empty string bindings");
    CHECK(ne.bindings_symid().empty(), "hard path: empty symid bindings");
    CHECK(m->dual_path_desync_hard_fail_total.load() == hard0 + 1, "hard_fail++");
    CHECK(m->envframe_desync_panic_count_total.load() == panic0 + 1, "desync panic++");
    CHECK(m->dual_path_desync_soft_continue_total.load() == 0, "no soft under Hard");
}

static void ac2_gc_walk_skip() {
    std::println("\n--- AC2: GCEnvWalkFn skips desynced frame ---");
    Evaluator::reset_envframe_dual_path_desync_mode_for_test();
    CompilerService cs;
    auto& ev = cs.evaluator();
    auto* m = metrics_of(ev);
    CHECK(m != nullptr, "metrics");

    const EnvId id = ev.alloc_env_frame();
    // inject → bindings_ longer than bindings_symid_ → desync
    ev.inject_envframe_dual_path_desync_for_test(id);
    CHECK(!ev.env_frame(id).ensure_dual_path_consistent(), "desynced frame");

    const auto skip0 = m->dual_path_desync_gc_walk_skipped_total.load();
    const auto hard0 = m->dual_path_desync_hard_fail_total.load();
    std::vector<std::int64_t> pairs, clos;
    ev.walk_env_frame_roots(pairs, clos);
    CHECK(m->dual_path_desync_gc_walk_skipped_total.load() == skip0 + 1, "gc skip++");
    CHECK(m->dual_path_desync_hard_fail_total.load() == hard0 + 1, "hard on gc skip");
    // Desynced frame should not contribute roots (symid had only int, not pair)
    (void)pairs;
    (void)clos;
}

static void ac3_soft_mode() {
    std::println("\n--- AC3: Soft mode continues; Hard restored ---");
    Evaluator::set_envframe_dual_path_desync_mode(1);
    CHECK(!Evaluator::envframe_dual_path_desync_is_hard(), "Soft mode");

    CompilerService cs;
    auto& ev = cs.evaluator();
    auto* m = metrics_of(ev);
    const EnvId id = ev.alloc_env_frame();
    ev.inject_envframe_dual_path_desync_for_test(id);

    const auto soft0 = m->dual_path_desync_soft_continue_total.load();
    const auto hard0 = m->dual_path_desync_hard_fail_total.load();
    Closure cl;
    cl.env_id = id;
    cl.bridge_epoch = ev.current_bridge_epoch();
    auto ne = ev.materialize_call_env(cl);
    // Soft: continues with copy of (desynced) frame bindings
    CHECK(!ne.bindings().empty(), "soft path materializes string bindings");
    CHECK(m->dual_path_desync_soft_continue_total.load() == soft0 + 1, "soft++");
    CHECK(m->dual_path_desync_hard_fail_total.load() == hard0, "no hard under Soft");

    Evaluator::reset_envframe_dual_path_desync_mode_for_test();
    CHECK(Evaluator::envframe_dual_path_desync_is_hard(), "reset → Hard");
}

static void ac4_query() {
    std::println("\n--- AC4: query surface schema-2116 ---");
    Evaluator::reset_envframe_dual_path_desync_mode_for_test();
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "eval");
    CHECK(href(cs, "schema-2116") == 2116, "schema-2116");
    CHECK(href(cs, "issue-2116") == 2116, "issue-2116");
    CHECK(href(cs, "dual-path-desync-hard-wired") == 1, "wired");
    CHECK(href(cs, "dual-path-desync-hard-default") == 1, "hard default");
    CHECK(href(cs, "dual_path_desync_hard_fail_total") >= 0, "hard_fail key");
    CHECK(href(cs, "dual-path-desync-hard-fail-total") >= 0, "hard_fail alias");
    CHECK(href(cs, "dual-path-desync-policy-mode") == 0, "mode Hard");
}

// Issue #4464: the #2116 check used to walk every capture binding on
// every call, in front of the #4350 snapshot. It now runs once, when
// that snapshot is built. A later inject still reaches the hard gate.
static void ac6_check_once_per_snapshot() {
    std::println("\n--- AC6 (#4464): dual-diverges check is once per snapshot ---");
    Evaluator::reset_envframe_dual_path_desync_mode_for_test();
    CompilerService cs;
    auto& ev = cs.evaluator();
    auto* m = metrics_of(ev);
    CHECK(m != nullptr, "metrics");
    if (!m)
        return;

    aura::ast::StringPool pool;
    Env src;
    src.set_pool(&pool);
    constexpr int kBinds = 400;
    for (int i = 0; i < kBinds; ++i)
        src.bind(std::format("pad{}", i), aura::compiler::types::make_int(i));
    const EnvId id = ev.alloc_env_frame_from_env(src);
    CHECK(id != NULL_ENV_ID, "frame");
    CHECK(ev.env_frame(id).ensure_dual_path_consistent(), "frame consistent");

    Closure cl;
    cl.env_id = id;
    cl.pool = &pool;
    cl.bridge_epoch = ev.current_bridge_epoch();

    const auto checks0 = Evaluator::capture_dual_diverge_checks_for_test();
    const auto hard0 = m->dual_path_desync_hard_fail_total.load();
    const void* first = nullptr;
    const void* last = nullptr;
    for (int i = 0; i < 50; ++i) {
        auto ne = ev.materialize_call_env(cl);
        if (i == 0) {
            first = ne.cap_snapshot().get();
            auto v = ne.lookup("pad399");
            CHECK(v && is_int(*v) && as_int(*v) == 399, "capture pad399 via snapshot");
        }
        if (i == 49)
            last = ne.cap_snapshot().get();
    }
    CHECK(first != nullptr && first == last, "one snapshot across 50 calls");
    CHECK(Evaluator::capture_dual_diverge_checks_for_test() - checks0 == 1,
          "one dual check for 50 calls");
    CHECK(m->dual_path_desync_hard_fail_total.load() == hard0, "clean frame: no hard_fail");

    ev.inject_envframe_dual_path_desync_for_test(id);
    auto ne = ev.materialize_call_env(cl);
    CHECK(ne.bindings().empty(), "post-inject hard: empty string bindings");
    CHECK(ne.bindings_symid().empty(), "post-inject hard: empty symid bindings");
    CHECK(!ne.cap_snapshot(), "post-inject: snapshot refused");
    CHECK(m->dual_path_desync_hard_fail_total.load() == hard0 + 1, "post-inject hard_fail++");
}

// Issue #5660: the O(1) post-bind assertion still records a real drift.
// A SymId the pool cannot resolve leaves bindings_ one entry short of
// bindings_symid_, exactly the asymmetry the old full walk caught.
static void ac5660_bind_path_drift() {
    std::println("\n--- #5660: O(1) post-bind drift detection ---");
    Evaluator ev;
    StringPool pool;
    ev.set_workspace_pool(&pool);
    const EnvId id = ev.alloc_env_frame();
    CHECK(id != NULL_ENV_ID, "#5660: alloc frame");
    auto& fr = ev.env_frame_mut(id);
    fr.pool_ = &pool;

    const auto before = ev.get_envframe_desync_detected();
    // 0xFFFFFFF0 is not interned: resolve() is empty, so bindings_ stays
    // shorter than bindings_symid_ (a real desync).
    fr.bind_symid_with_linear_state(0xFFFFFFF0u, make_int(1), 0);
    const auto after = ev.get_envframe_desync_detected();
    CHECK(after == before + 1, "#5660: O(1) check bumps desync on the drifted bind");
    CHECK(fr.bindings_.empty() && fr.bindings_symid_.size() == 1,
          "#5660: drift shape is bindings_ short of bindings_symid_");

    // Pin the #5660 perf shape: both bind paths use the O(1) just-bound
    // check and never call the full O(n) walk.
    const auto env_src = read_file("src/compiler/evaluator_env.cpp");
    auto segment = [&](const char* begin_sig, const char* end_sig) {
        const auto b = env_src.find(begin_sig);
        if (b == std::string::npos)
            return std::string{};
        const auto e = env_src.find(end_sig, b);
        if (e == std::string::npos || e <= b)
            return std::string{};
        return env_src.substr(b, e - b);
    };
    const auto bind_name = segment("void EnvFrame::bind_with_linear_state",
                                   "void EnvFrame::bind_symid_with_linear_state");
    const auto bind_sym = segment("void EnvFrame::bind_symid_with_linear_state",
                                  "bool EnvFrame::ensure_dual_path_consistent");
    CHECK(bind_name.find("Issue #5660") != std::string::npos, "#5660: name bind cites the fix");
    CHECK(bind_sym.find("Issue #5660") != std::string::npos, "#5660: symid bind cites the fix");
    CHECK(bind_name.find("\n    ensure_dual_path_consistent();") == std::string::npos,
          "#5660: name bind has no full dual-path walk");
    CHECK(bind_sym.find("\n    ensure_dual_path_consistent();") == std::string::npos,
          "#5660: symid bind has no full dual-path walk");
}

static void ac5_source() {
    std::println("\n--- AC5: source wiring ---");
    auto env = read_file("src/compiler/evaluator_env.cpp");
    auto om = read_file("src/compiler/observability_metrics.h");
    auto q = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
    CHECK(env.find("Issue #2116") != std::string::npos || env.find("#2116") != std::string::npos,
          "env cites #2116");
    CHECK(env.find("dual_path_desync_hard_fail_total") != std::string::npos, "materialize hard");
    CHECK(env.find("materialize-dual-desync") != std::string::npos, "dangling site");
    CHECK(env.find("dual_path_desync_gc_walk_skipped_total") != std::string::npos, "gc skip");
    CHECK(env.find("inject_envframe_dual_path_desync_for_test") != std::string::npos, "inject");
    CHECK(om.find("dual_path_desync_hard_fail_total") != std::string::npos, "metrics field");
    CHECK(q.find("schema-2116") != std::string::npos, "query schema");
    CHECK(q.find("query:envframe-dualpath-policy-stats") != std::string::npos, "policy query");
}

} // namespace

int run_test_dual_path_desync_hard_fail() {
    std::println("=== Issue #2116: dual-path desync hard-fail ===");
    ac1_hard_materialize();
    ac2_gc_walk_skip();
    ac3_soft_mode();
    ac4_query();
    ac5_source();
    ac6_check_once_per_snapshot();
    ac5660_bind_path_drift();
    Evaluator::reset_envframe_dual_path_desync_mode_for_test();
    std::println("\n=== Results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_dual_path_desync_hard_fail();
}
#endif
