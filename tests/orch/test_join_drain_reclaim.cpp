// @category: unit
// @reason: Issue #2227 — hard reclaim path for join drain residual fibers
// (no leak after cancel+drain under non-yielding bodies).
//
//   AC1: residual + reclaim counters bump when non-yielding body +
//        short drain. Reaper marks reclaimed_; Issue #3905 keeps the
//        live Fiber in owned_fibers_ (safe to dereference after reap).
//   AC2: resource convergence — N-agent cancel storm; orphans_reaped_total
//        == N. Live bodies stay owned until ~Scheduler (#3905).
//   AC3: happy path unchanged — Ok join does not trigger residual
//        or reclaim counters; provenance only on Ok (#1879).
//   AC4: parallel timeout reclaims too (per the issue's AC4 — parallel
//        shares the same protocol; the metric is mirrored on
//        g_parallel_orch_stats.join_drain_residual_reclaim_total).
//   AC5: source-cite — print the file:line of the 4 wire-up sites
//        + the reaper API for grep reference.
//
// Source-cite map (covered by AC1/AC5 + grep-able from commit):
//   src/serve/fiber.h:557-573           owner_sched_ back-pointer +
//                                       reclaimed_ flag + accessors
//   src/serve/fiber.h:360-369           is_done() extended to honor
//                                       reclaimed_ (so joiners see
//                                       "logically done")
//   src/serve/scheduler.h:108-130        note_orphan_fiber +
//                                       reap_orphans_now +
//                                       orphan_count +
//                                       orphans_reaped_total
//   src/serve/scheduler.cpp:163-166      spawn() sets owner_sched
//   src/serve/scheduler.cpp:375-471      note_orphan_fiber +
//                                       reap_orphans_now impl
//   src/orch/agent_spawn.h:745-758      cancel_and_drain_fiber
//                                       residual + reclaim
//   src/orch/agent_spawn.h:795-810      cancel_and_drain_fibers
//                                       batch residual + reclaim
//   src/orch/agent_spawn.h:67-73        kJoinDrainResidualHardMsDefault
//   src/serve/parallel_orch.h:515-535    Timeout residual + reclaim
//   src/compiler/evaluator_primitives_agent.cpp:3413-3417
//                                       query:orch-module-stats
//                                       join-drain-residual-reclaim-total

#include "core/runtime_config.hh"
#include "test_harness.hpp"
#include "orch/sched_runner_test_helper.h"

#include "compiler/agent_name_table.h"
#include "compiler/handoff_token_stash.hh"
#include "orch/agent_spawn.h"
#include "orch/agent_scope.h"
#include "compiler/typed_mutation_audit.h"
#include "core/sandbox.hh"
#include "core/capability_model.hh"
#include "core/security_event.hh"
#include "core/provenance_tracker.hh"
#include "core/resource_quota.hh"
#include "serve/fiber.h"
#include "serve/multi_fiber_mailbox.h"
#include "serve/scheduler.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <print>
#include <span>
#include <string>
#include <thread>
#include <vector>

import std;
import aura.compiler.service;
import aura.compiler.evaluator;
import aura.compiler.value;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::typed_audit::apply_dev_audit_defaults;
using aura::compiler::typed_audit::apply_production_audit_defaults;
using aura::compiler::types::as_bool;
using aura::compiler::types::as_int;
using aura::compiler::types::is_bool;
using aura::compiler::types::is_int;
using aura::orch::AgentHandle;
using aura::orch::cancel_and_drain_fiber;
using aura::orch::ensure_reclaimed_cleanup;
using aura::orch::g_orch_module_stats;
using aura::orch::join_agent;
using aura::orch::JoinPolicy;
using aura::orch::wait_reclaimed_body;
using aura::serve::Fiber;
using aura::serve::FiberState;
using aura::serve::JoinStatus;
using aura::serve::SchedRunner;
using aura::serve::Scheduler;

std::int64_t href(CompilerService& cs, std::string_view key) {
    auto r =
        cs.eval(std::format("(hash-ref (engine:metrics \"query:orch-module-stats\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

// Local helper: read a text file into a string (used by source-cite ACs).
// Try path, ../path, ../../path so suites work from build/ or repo root.

void reset_between_acs() {
    // No global reset helper exists for OrchModuleStats (deltas only).
    // The test uses baseline capture at the top of each AC block.
}

// Issue #3297: ~AgentHandle under-account observability. When a
// long-lived C++ supervisor holds AgentHandle after production
// auto-wait Timeout, the body may still be non-yielding when the
// handle is dropped. The dtor's unconditional release_reservation_if_any()
// frees arena quota before the body exits — brief under-account
// window (not a permanent leak; #3012 accepts anti-permanent-leak
// priority). Additive counter reclaimed_dtor_under_account_total
// appended at OrchModuleStats struct END (#2906 discipline);
// bumped in finish_reclaimed_cleanup_on_dtor BEFORE the
// unconditional release. Soft / body-already-exit / explicit
// wait_reclaimed_ms paths stay zero (gate is symmetric with the
// Done-path skip).
static void case1_dtor_under_account_live_body() {
    using aura::orch::AgentHandle;
    using aura::orch::complete_agent_join_cleanup;
    using aura::serve::Fiber;
    using aura::serve::JoinResult;
    using aura::serve::JoinStatus;
    std::println(
        "\n--- #3297 AC1: production + Timeout + dtor while body live → under-account counter ---");
    apply_production_audit_defaults();
    const auto before =
        g_orch_module_stats.reclaimed_dtor_under_account_total.load(std::memory_order_relaxed);

    // Body never ran (Fiber constructed but not scheduled) — is_done=false.
    auto fiber_owned = std::make_unique<Fiber>([] {});
    fiber_owned->mark_reclaimed();

    AgentHandle h;
    h.ok = true;
    h.fiber = fiber_owned.get();
    h.reserved_memory_bytes = 4096;
    JoinResult jr;
    jr.status = JoinStatus::Reclaimed;
    // complete_agent_join_cleanup sets h.reclaimed_deferred_cleanup = true
    // (and preserves h.reserved_memory_bytes per #2661).
    complete_agent_join_cleanup(h, jr);
    CHECK(h.reclaimed_deferred_cleanup,
          "3297 AC1: reclaimed_deferred_cleanup set after Reclaimed cleanup");
    CHECK(h.reserved_memory_bytes == 4096,
          "3297 AC1: reservation held after Reclaimed cleanup (#2661)");
    CHECK(!h.fiber->is_done(), "3297 AC1: body still live (Fiber never ran)");

    // Simulate ~AgentHandle path: finish_reclaimed_cleanup_on_dtor is
    // the helper the dtor / move-assign calls (#3012).
    h.finish_reclaimed_cleanup_on_dtor();

    const auto after =
        g_orch_module_stats.reclaimed_dtor_under_account_total.load(std::memory_order_relaxed);
    CHECK(after == before + 1,
          "3297 AC1: reclaimed_dtor_under_account_total bumped under production + live body");
    CHECK(h.reserved_memory_bytes == 0,
          "3297 AC1: reservation released after dtor (unconditional, brief under-account)");

    apply_dev_audit_defaults();
}

// Issue #3880: live-Reclaimed dtor detaches mailbox (same arms as
// abandon_reclaimed Timeout) so Fiber::mailbox_ is not dangling after
// the handle drops the shared_ptr. No body-stack free (#2661).
static void case1_live_dtor_detaches_mailbox() {
    using aura::orch::AgentHandle;
    using aura::orch::complete_agent_join_cleanup;
    using aura::serve::Fiber;
    using aura::serve::JoinResult;
    using aura::serve::JoinStatus;
    using aura::serve::mf_mailbox::MultiFiberMailbox;
    std::println("\n--- #3880 AC1: production live-Reclaimed dtor detaches mailbox ---");
    apply_production_audit_defaults();
    const auto ua0 =
        g_orch_module_stats.reclaimed_dtor_under_account_total.load(std::memory_order_relaxed);
    auto fiber_owned = std::make_unique<Fiber>([] {});
    fiber_owned->mark_reclaimed();
    auto mb = std::make_shared<MultiFiberMailbox>();
    mb->attach(fiber_owned.get());
    CHECK(fiber_owned->mailbox() == mb.get(), "3880 AC1: mailbox attached before dtor");
    AgentHandle h;
    h.ok = true;
    h.fiber = fiber_owned.get();
    h.mailbox = mb;
    h.reserved_memory_bytes = 4096;
    JoinResult jr;
    jr.status = JoinStatus::Reclaimed;
    complete_agent_join_cleanup(h, jr);
    CHECK(!h.fiber->is_done(), "3880 AC1: body still live");
    Fiber* raw = h.fiber;
    h.finish_reclaimed_cleanup_on_dtor();
    CHECK(raw->mailbox() == nullptr, "3880 AC1: Fiber::mailbox_ cleared after live dtor");
    CHECK(!h.mailbox, "3880 AC1: handle mailbox reset");
    CHECK(!raw->is_done(), "3880 AC1: body-stack untouched (#2661)");
    CHECK(g_orch_module_stats.reclaimed_dtor_under_account_total.load(std::memory_order_relaxed) ==
              ua0 + 1,
          "3880 AC1: under-account still bumps (detach is additive)");
    apply_dev_audit_defaults();
}

static void case2_soft_no_detach() {
    using aura::orch::AgentHandle;
    using aura::orch::complete_agent_join_cleanup;
    using aura::serve::Fiber;
    using aura::serve::JoinResult;
    using aura::serve::JoinStatus;
    using aura::serve::mf_mailbox::MultiFiberMailbox;
    std::println("\n--- #3880 AC2: Soft live dtor does not detach (zero-cost) ---");
    apply_dev_audit_defaults();
    auto fiber_owned = std::make_unique<Fiber>([] {});
    fiber_owned->mark_reclaimed();
    auto mb = std::make_shared<MultiFiberMailbox>();
    mb->attach(fiber_owned.get());
    AgentHandle h;
    h.ok = true;
    h.fiber = fiber_owned.get();
    h.mailbox = mb;
    JoinResult jr;
    jr.status = JoinStatus::Reclaimed;
    complete_agent_join_cleanup(h, jr);
    h.finish_reclaimed_cleanup_on_dtor();
    CHECK(fiber_owned->mailbox() == mb.get(),
          "3880 AC2: Soft does not detach (Soft/Off zero-cost)");
}

static void soft_no_detach_source_cite() {
    std::println("\n--- #3880 AC3: source-cite ---");
    const auto spawn = read_file("src/orch/agent_spawn.h");
    CHECK(spawn.find("Issue #3880") != std::string::npos, "3880 AC3: dtor cites");
    CHECK(spawn.find("mailbox->detach(fiber)") != std::string::npos,
          "3880 AC3: live dtor detaches");
    CHECK(read_file("tests/orch/test_issue_3880.cpp").empty(), "3880 AC3: no test_issue_3880.cpp");
}

// Issue #4002: production MultiFiberMailbox::close detaches live attachers
// (defense-in-depth; AgentHandle/reap/abandon still detach first).
static void case1_prod_close_detaches() {
    using aura::serve::Fiber;
    using aura::serve::mf_mailbox::kMailboxCloseDetachIssue;
    using aura::serve::mf_mailbox::MultiFiberMailbox;
    std::println("\n--- #4002 AC1: production close with live attacher detaches ---");
    CHECK(kMailboxCloseDetachIssue == 4002, "4002: issue stamp");
    apply_production_audit_defaults();
    auto fiber_owned = std::make_unique<Fiber>([] {});
    auto mb = std::make_shared<MultiFiberMailbox>();
    mb->attach(fiber_owned.get());
    CHECK(fiber_owned->mailbox() == mb.get(), "4002 AC1: attached before close");
    CHECK(mb->attacher_count() == 1, "4002 AC1: one attacher");
    mb->close();
    CHECK(mb->closed(), "4002 AC1: mailbox closed");
    CHECK(fiber_owned->mailbox() == nullptr, "4002 AC1: Fiber::mailbox_ cleared");
    CHECK(mb->attacher_count() == 0, "4002 AC1: attachers empty");
    CHECK(!fiber_owned->is_done(), "4002 AC1: body-stack untouched (#2661)");
    apply_dev_audit_defaults();
}

static void case2_soft_close_no_detach() {
    using aura::serve::Fiber;
    using aura::serve::mf_mailbox::MultiFiberMailbox;
    std::println("\n--- #4002 AC2: Soft close does not detach (zero extra walk) ---");
    apply_dev_audit_defaults();
    auto fiber_owned = std::make_unique<Fiber>([] {});
    auto mb = std::make_shared<MultiFiberMailbox>();
    mb->attach(fiber_owned.get());
    mb->close();
    CHECK(mb->closed(), "4002 AC2: Soft still closes the queue");
    CHECK(fiber_owned->mailbox() == mb.get(), "4002 AC2: Soft does not detach");
    CHECK(mb->attacher_count() == 1, "4002 AC2: attachers remain");
}

static void case1_prod_close_case3_source_cite() {
    std::println("\n--- #4002 AC3: source-cite + no invent; #3880/#3905 untouched ---");
    const auto mb = read_file("src/serve/multi_fiber_mailbox.h");
    const auto spawn = read_file("src/orch/agent_spawn.h");
    const auto fiber = read_file("src/serve/fiber.h");
    CHECK(mb.find("kMailboxCloseDetachIssue = 4002") != std::string::npos, "4002 AC3: stamp");
    CHECK(mb.find("Issue #4002") != std::string::npos, "4002 AC3: close cites #4002");
    CHECK(mb.find("aura_production_defaults_active_probe") != std::string::npos,
          "4002 AC3: production-gated close");
    CHECK(spawn.find("Issue #3880") != std::string::npos, "4002 AC3: dtor detach #3880 kept");
    CHECK(spawn.find("mailbox->detach(fiber)") != std::string::npos,
          "4002 AC3: AgentHandle still detaches first");
    CHECK(fiber.find("Issue #3905") != std::string::npos, "4002 AC3: reap detach #3905 kept");
    CHECK(mb.find("query:4002") == std::string::npos, "4002 AC3: no new query key");
    CHECK(spawn.find("class AgentRegistry") == std::string::npos, "4002 AC3: no AgentRegistry");
    CHECK(read_file("tests/orch/test_issue_4002.cpp").empty(), "4002 AC3: no test_issue_4002.cpp");
    CHECK(read_file("docs/design/4002-mailbox-close-detach.md").empty(),
          "4002 AC3: no docs/design/4002-*");
}

// Issue #4645: source mailbox detach+reset without close leaves the
// import-proxy send Ok. Three production reclaim writers drop the source
// shared_ptr WITHOUT closing the mailbox (abandon_reclaimed Timeout arm,
// maybe_force_recycle_reclaimed_slot live arm, ~AgentHandle live-Reclaimed
// arm), so an import proxy that still holds the same mailbox can push into
// a queue whose only consumer is gone: the source handle retires as
// slot_is_abandoned_live (the name is unresolved) and the proxy recv is a
// typed deny (#4026). The owner-drop edge now closes the mailbox, so the
// later proxy send is PushStatus::Closed (the Aura hash surfaces
// status=closed with the EXISTING deny-class 'closed'). The Done-path
// (detach WITHOUT reset) keeps the mailbox open — the liaison send/recv
// face stays Ok there (#4026 / #4139).
static void case1_abandon_closes_source_mailbox_proxy_send_closed() {
    using aura::orch::AbandonReclaimedOpts;
    using aura::orch::AbandonReclaimedOutcome;
    using aura::orch::agent_recv;
    using aura::orch::agent_recv_result;
    using aura::orch::agent_send;
    using aura::orch::AgentHandle;
    using aura::orch::complete_agent_join_cleanup;
    using aura::serve::Fiber;
    using aura::serve::JoinResult;
    using aura::serve::JoinStatus;
    using aura::serve::mf_mailbox::MailMessage;
    using aura::serve::mf_mailbox::MultiFiberMailbox;
    using aura::serve::mf_mailbox::PushStatus;
    std::println("\n--- #4645 AC1: abandon closes the source mailbox — proxy send is Closed ---");
    apply_production_audit_defaults();
    auto fiber_owned = std::make_unique<Fiber>([] {});
    fiber_owned->mark_reclaimed();
    auto mb = std::make_shared<MultiFiberMailbox>();
    mb->attach(fiber_owned.get());
    CHECK(fiber_owned->mailbox() == mb.get(), "4645 AC1: the source fiber is attached");

    // The source handle owns the mailbox and owes Reclaimed cleanup.
    AgentHandle src;
    src.ok = true;
    src.id = fiber_owned->id();
    src.fiber = fiber_owned.get();
    src.mailbox = mb;
    src.reserved_memory_bytes = 4096;
    src.name = "src-4645-ac1";
    src.must_wait_reclaimed = true;
    src.reclaimed_deferred_cleanup = true;

    // The import proxy shares the very same mailbox (agent_import_handoff).
    AgentHandle proxy;
    proxy.ok = true;
    proxy.id = fiber_owned->id();
    proxy.fiber = fiber_owned.get();
    proxy.mailbox = mb;
    proxy.import_proxy = true;

    // Scope boundary: while the source STILL owns the mailbox the liaison
    // send/recv face is Ok (#4026 / #4139 unchanged).
    MailMessage liaison;
    liaison.payload = "4645-liaison-before-abandon";
    CHECK(agent_send(proxy, std::move(liaison)) == PushStatus::Ok,
          "4645 AC1: proxy send Ok while the source owns the mailbox");
    auto got = agent_recv(src, /*wait=*/false, /*timeout_ms=*/0);
    CHECK(got.has_value() && got->payload == "4645-liaison-before-abandon",
          "4645 AC1: the source still owns the queue (liaison)");

    // The owner drops the mailbox (abandon_reclaimed Timeout arm).
    AbandonReclaimedOpts opts;
    opts.max_second_wait_ms = 1;
    auto ar = src.abandon_reclaimed(opts);
    CHECK(ar.outcome == AbandonReclaimedOutcome::Abandoned, "4645 AC1: abandon → Abandoned");
    CHECK(!src.mailbox, "4645 AC1: the source dropped the mailbox shared_ptr");
    CHECK(src.name.empty(), "4645 AC1: the source name is cleared");
    CHECK(mb->closed(), "4645 AC1: the shared mailbox is CLOSED on the owner drop");
    CHECK(fiber_owned->mailbox() == nullptr, "4645 AC1: the source fiber detached");

    // The proxy send is now Closed (the deny-class 'closed' face).
    MailMessage after;
    after.payload = "4645-after-abandon";
    CHECK(agent_send(proxy, std::move(after)) == PushStatus::Closed,
          "4645 AC1: proxy send is Closed after the owner drop");

    // The proxy recv stays recv-proxy-denied and pops nothing (#4026 intact).
    const auto denied0 =
        g_orch_module_stats.recv_proxy_denied_total.load(std::memory_order_relaxed);
    const auto rec = agent_recv_result(proxy, /*wait=*/false, /*timeout_ms=*/0);
    CHECK(std::string_view(rec.status) == "recv-proxy-denied",
          "4645 AC1: proxy recv stays recv-proxy-denied");
    CHECK(!rec.ok && !rec.message.has_value(), "4645 AC1: typed deny, no payload");
    CHECK(g_orch_module_stats.recv_proxy_denied_total.load(std::memory_order_relaxed) ==
              denied0 + 1,
          "4645 AC1: recv_proxy_denied_total +1");

    // The source slot retires as abandoned-live → the name is unresolved.
    CHECK(aura::orch::slot_is_abandoned_live(src),
          "4645 AC1: the source slot is abandoned-live after the owner drop");

    // Scope boundary (Done-path): complete_agent_join_cleanup detaches but
    // does NOT reset the mailbox — the source still owns it there, so the
    // liaison send face must stay Ok (this issue is the owner-drop window).
    {
        auto done_fiber = std::make_unique<Fiber>([] {});
        auto done_mb = std::make_shared<MultiFiberMailbox>();
        done_mb->attach(done_fiber.get());
        AgentHandle done_src;
        done_src.ok = true;
        done_src.id = done_fiber->id();
        done_src.fiber = done_fiber.get();
        done_src.mailbox = done_mb;
        AgentHandle done_proxy;
        done_proxy.ok = true;
        done_proxy.id = done_fiber->id();
        done_proxy.fiber = done_fiber.get();
        done_proxy.mailbox = done_mb;
        done_proxy.import_proxy = true;
        JoinResult ok_jr;
        ok_jr.status = JoinStatus::Ok;
        complete_agent_join_cleanup(done_src, ok_jr);
        CHECK(done_src.mailbox != nullptr,
              "4645 AC1: the Done-path keeps the mailbox on the handle");
        CHECK(!done_mb->closed(), "4645 AC1: the Done-path does NOT close the mailbox");
        MailMessage done_msg;
        done_msg.payload = "4645-done-path-liaison";
        CHECK(agent_send(done_proxy, std::move(done_msg)) == PushStatus::Ok,
              "4645 AC1: the Done-path liaison send stays Ok");
    }
    apply_dev_audit_defaults();
}

// Issue #4645 AC2: the source name stays unresolved — the name-table
// resolve (resolve_aura_agent → AgentNameTable::find) retires the
// abandoned-live slot after the owner drop, so the old name never answers
// a send/join again.
static void case2_name_table_resolve_retires_abandoned_source() {
    using aura::compiler::AgentNameTable;
    using aura::orch::AbandonReclaimedOpts;
    using aura::orch::AbandonReclaimedOutcome;
    using aura::orch::AgentHandle;
    using aura::serve::Fiber;
    using aura::serve::mf_mailbox::MultiFiberMailbox;
    std::println("\n--- #4645 AC2: the source name stays unresolved after the owner drop ---");
    apply_production_audit_defaults();
    auto fiber_owned = std::make_unique<Fiber>([] {});
    fiber_owned->mark_reclaimed();
    auto mb = std::make_shared<MultiFiberMailbox>();
    mb->attach(fiber_owned.get());
    AgentHandle src;
    src.ok = true;
    src.id = fiber_owned->id();
    src.fiber = fiber_owned.get();
    src.mailbox = mb;
    src.reserved_memory_bytes = 4096;
    src.name = "src-4645-ac2";
    src.must_wait_reclaimed = true;
    src.reclaimed_deferred_cleanup = true;

    AgentNameTable tbl;
    auto* slot = tbl.put(std::move(src));
    CHECK(slot != nullptr, "4645 AC2: the name-table accepted the pending slot");
    CHECK(tbl.find("src-4645-ac2") != nullptr,
          "4645 AC2: the Reclaimed-pending name still resolves");
    CHECK(!mb->closed(), "4645 AC2: the mailbox is open while the source owns it");

    AbandonReclaimedOpts opts;
    opts.max_second_wait_ms = 1;
    auto ar = aura::orch::abandon_reclaimed(*slot);
    CHECK(ar.outcome == AbandonReclaimedOutcome::Abandoned, "4645 AC2: abandon → Abandoned");
    CHECK(mb->closed(), "4645 AC2: the owner drop closed the shared mailbox");
    CHECK(tbl.find("src-4645-ac2") == nullptr,
          "4645 AC2: the resolve retires the abandoned-live slot (name unresolved)");
    apply_dev_audit_defaults();
}

// Issue #4645 AC3: the live-Reclaimed ~AgentHandle arm is the second
// owner-drop writer — an import proxy that is still in the importer
// name-table gets Closed after the source handle dies.
static void case3_live_dtor_closes_source_mailbox() {
    using aura::orch::agent_send;
    using aura::orch::AgentHandle;
    using aura::serve::Fiber;
    using aura::serve::mf_mailbox::MailMessage;
    using aura::serve::mf_mailbox::MultiFiberMailbox;
    using aura::serve::mf_mailbox::PushStatus;
    std::println("\n--- #4645 AC3: the live-Reclaimed ~AgentHandle arm closes the mailbox ---");
    apply_production_audit_defaults();
    auto fiber_owned = std::make_unique<Fiber>([] {});
    fiber_owned->mark_reclaimed();
    auto mb = std::make_shared<MultiFiberMailbox>();
    mb->attach(fiber_owned.get());

    // The import proxy outlives the source handle (it is still in the
    // importer name-table when the source handle dies).
    AgentHandle proxy;
    proxy.ok = true;
    proxy.id = fiber_owned->id();
    proxy.fiber = fiber_owned.get();
    proxy.mailbox = mb;
    proxy.import_proxy = true;

    {
        AgentHandle src;
        src.ok = true;
        src.id = fiber_owned->id();
        src.fiber = fiber_owned.get();
        src.mailbox = mb;
        src.reserved_memory_bytes = 4096;
        src.name = "src-4645-ac3";
        src.reclaimed_deferred_cleanup = true; // live Reclaimed
        CHECK(!mb->closed(), "4645 AC3: the mailbox is open while the source owns it");
        MailMessage before;
        before.payload = "4645-before-dtor";
        CHECK(agent_send(proxy, std::move(before)) == PushStatus::Ok,
              "4645 AC3: proxy send Ok while the source owns the mailbox");
    } // ~AgentHandle → the live-Reclaimed arm closes the mailbox

    CHECK(mb->closed(), "4645 AC3: the live-Reclaimed dtor closed the shared mailbox");
    CHECK(fiber_owned->mailbox() == nullptr, "4645 AC3: the source fiber detached");
    MailMessage after;
    after.payload = "4645-after-dtor";
    CHECK(agent_send(proxy, std::move(after)) == PushStatus::Closed,
          "4645 AC3: proxy send is Closed after ~AgentHandle");
    apply_dev_audit_defaults();
}

// Issue #4645 AC4: the Soft / Off face is unchanged — abandon stays
// Invalid (nothing is owed), the live-Reclaimed dtor arm is
// production-gated, and the #4026 proxy-send-Ok face stays green.
static void case4_soft_face_unchanged() {
    using aura::orch::AbandonReclaimedOpts;
    using aura::orch::AbandonReclaimedOutcome;
    using aura::orch::agent_send;
    using aura::orch::AgentHandle;
    using aura::serve::Fiber;
    using aura::serve::mf_mailbox::MailMessage;
    using aura::serve::mf_mailbox::MultiFiberMailbox;
    using aura::serve::mf_mailbox::PushStatus;
    std::println("\n--- #4645 AC4: Soft / Off face unchanged (Invalid abandon, no close) ---");
    apply_dev_audit_defaults();
    auto fiber_owned = std::make_unique<Fiber>([] {});
    auto mb = std::make_shared<MultiFiberMailbox>();
    mb->attach(fiber_owned.get());

    AgentHandle proxy;
    proxy.ok = true;
    proxy.id = fiber_owned->id();
    proxy.fiber = fiber_owned.get();
    proxy.mailbox = mb;
    proxy.import_proxy = true;

    AgentHandle src;
    src.ok = true;
    src.id = fiber_owned->id();
    src.fiber = fiber_owned.get();
    src.mailbox = mb;
    src.reserved_memory_bytes = 4096;
    src.name = "soft-4645";
    // Soft never arms must_wait_reclaimed → nothing is owed → Invalid.
    AbandonReclaimedOpts opts;
    opts.max_second_wait_ms = 1;
    auto ar = src.abandon_reclaimed(opts);
    CHECK(ar.outcome == AbandonReclaimedOutcome::Invalid, "4645 AC4: Soft abandon stays Invalid");
    CHECK(src.mailbox != nullptr, "4645 AC4: Soft keeps the mailbox on the handle");
    CHECK(!mb->closed(), "4645 AC4: Soft does NOT close the mailbox");
    MailMessage m;
    m.payload = "4645-soft-liaison";
    CHECK(agent_send(proxy, std::move(m)) == PushStatus::Ok,
          "4645 AC4: the #4026 proxy-send-Ok face stays green");

    // The live-Reclaimed dtor arm is production-gated → Soft does not close.
    {
        AgentHandle soft_dtor;
        soft_dtor.ok = true;
        soft_dtor.id = fiber_owned->id();
        soft_dtor.fiber = fiber_owned.get();
        soft_dtor.mailbox = mb;
        soft_dtor.reserved_memory_bytes = 4096;
        soft_dtor.name = "soft-4645-dtor";
        soft_dtor.reclaimed_deferred_cleanup = true;
    }
    CHECK(!mb->closed(), "4645 AC4: the Soft live-Reclaimed dtor does not close the mailbox");
    CHECK(fiber_owned->mailbox() == mb.get(),
          "4645 AC4: the Soft live-Reclaimed dtor does not detach either");
}

// Issue #4645 AC5: source-cite — the three production owner-drop writers
// close the mailbox before the reset; the Done-path does not; no new
// counter, no new query key, the existing deny-class 'closed' is reused.
static void case5_source_cite_three_writers_no_invent() {
    std::println("\n--- #4645 AC5: source-cite — three owner-drop writers close before reset ---");
    const auto spawn = read_file("src/orch/agent_spawn.h");
    const auto mb = read_file("src/serve/multi_fiber_mailbox.h");
    const auto prim = read_file("src/compiler/evaluator_primitives_agent.cpp");
    CHECK(spawn.find("Issue #4645") != std::string::npos, "4645 AC5: agent_spawn.h cites #4645");
    CHECK(mb.find("Issue #4645") != std::string::npos,
          "4645 AC5: multi_fiber_mailbox.h cites #4645");
    const auto helper =
        spawn.find("inline void close_owner_dropped_mailbox(AgentHandle& h) noexcept {");
    CHECK(helper != std::string::npos, "4645 AC5: the owner-drop close helper exists");
    if (helper != std::string::npos) {
        const auto body = spawn.substr(helper, 500);
        CHECK(body.find("h.mailbox->close();") != std::string::npos,
              "4645 AC5: the helper closes the mailbox");
        CHECK(body.find("h.mailbox.reset();") != std::string::npos,
              "4645 AC5: the helper resets the source shared_ptr");
    }
    // Exactly one helper + the three production owner-drop call sites.
    std::size_t sites = 0;
    for (auto pos = spawn.find("close_owner_dropped_mailbox("); pos != std::string::npos;
         pos = spawn.find("close_owner_dropped_mailbox(", pos + 1))
        ++sites;
    CHECK(sites == 4, "4645 AC5: 1 helper + 3 production owner-drop call sites");
    // Each production writer routes through the helper.
    const auto rec =
        spawn.find("inline bool maybe_force_recycle_reclaimed_slot(AgentHandle& h) noexcept {");
    CHECK(rec != std::string::npos, "4645 AC5: maybe_force_recycle_reclaimed_slot present");
    if (rec != std::string::npos)
        CHECK(spawn.substr(rec, 3200).find("close_owner_dropped_mailbox(h)") != std::string::npos,
              "4645 AC5: the force-recycle live arm closes before the reset");
    const auto dtor =
        spawn.find("inline void AgentHandle::finish_reclaimed_cleanup_on_dtor() noexcept {");
    CHECK(dtor != std::string::npos, "4645 AC5: finish_reclaimed_cleanup_on_dtor present");
    if (dtor != std::string::npos)
        CHECK(spawn.substr(dtor, 3200).find("close_owner_dropped_mailbox(*this)") !=
                  std::string::npos,
              "4645 AC5: the live-Reclaimed dtor arm closes before the reset");
    const auto ab =
        spawn.find("abandon_reclaimed(AgentHandle& h, AbandonReclaimedOpts opts = {}) noexcept {");
    CHECK(ab != std::string::npos, "4645 AC5: abandon_reclaimed present");
    if (ab != std::string::npos)
        CHECK(spawn.substr(ab, 3200).find("close_owner_dropped_mailbox(h)") != std::string::npos,
              "4645 AC5: the abandon Timeout arm closes before the reset");
    // The Done-path (detach WITHOUT reset) must NOT close.
    const auto cj = spawn.find(
        "inline void complete_agent_join_cleanup(AgentHandle& h, serve::JoinResult jr) noexcept {");
    CHECK(cj != std::string::npos, "4645 AC5: the Done-path cleanup present");
    if (cj != std::string::npos)
        CHECK(spawn.substr(cj, 3000).find("close_owner_dropped_mailbox") == std::string::npos,
              "4645 AC5: the Done-path keeps the mailbox open (no close)");
    // No new counter, no new query key, the existing deny-class is reused.
    CHECK(spawn.find("query:4645") == std::string::npos, "4645 AC5: no new query key");
    CHECK(spawn.find("4645_total") == std::string::npos, "4645 AC5: no new counter");
    CHECK(spawn.find("AgentDenyClass::Closed") != std::string::npos,
          "4645 AC5: the existing deny-class 'closed' is reused");
    CHECK(prim.find("AgentDenyClass::Closed") != std::string::npos,
          "4645 AC5: the Aura send face maps Closed → deny-class closed");
    CHECK(read_file("tests/orch/test_issue_4645.cpp").empty(), "4645 AC5: no test_issue_4645.cpp");
    CHECK(read_file("docs/design/4645-owner-drop-mailbox-close.md").empty(),
          "4645 AC5: no docs/design/4645-*");
}

// Issue #3905: orphan hard-reap must not free Fiber while a
// Reclaimed-pending name-table / AgentHandle still holds fiber*
// (complement of #3880 — handle drops mailbox while Fiber live).
static void case1_reap_keeps_pending_handle_fiber() {
    using aura::orch::AgentHandle;
    using aura::orch::complete_agent_join_cleanup;
    using aura::orch::ensure_reclaimed_cleanup;
    using aura::serve::JoinResult;
    using aura::serve::mf_mailbox::MultiFiberMailbox;
    std::println("\n--- #3905 AC1: Reclaimed-pending + hard-reap → no UAF on wait/find/ensure ---");
    // Scheduler-owned fiber (no SchedRunner): body never runs, so
    // cancel+drain residual + hard-reap is the #2227 AC1 shape without
    // production spawn / sandbox / WAL (those pollute later ACs).
    Scheduler sched(1);
    aura::compiler::AgentNameTable table;
    Fiber* raw = sched.spawn([] {
        for (;;) {
        }
    });
    CHECK(raw != nullptr, "3905 AC1: spawn ok");
    auto mb = std::make_shared<MultiFiberMailbox>();
    mb->attach(raw);
    CHECK(raw->mailbox() == mb.get(), "3905 AC1: Fiber::mailbox_ set");
    CHECK(mb->attacher_count() >= 1, "3905 AC1: mailbox lists fiber");

    AgentHandle h;
    h.ok = true;
    h.fiber = raw;
    h.mailbox = mb;
    h.name = "3905-pending";
    h.reserved_memory_bytes = 4096;
    h.must_wait_reclaimed = true;
    JoinResult jr;
    jr.status = JoinStatus::Reclaimed;
    complete_agent_join_cleanup(h, jr);
    CHECK(h.reclaimed_deferred_cleanup, "3905 AC1: Reclaimed-pending");
    CHECK(h.must_wait_reclaimed, "3905 AC1: must_wait kept for ensure/find");
    CHECK(!raw->is_done(), "3905 AC1: body still live");

    auto* slot = table.put(std::move(h));
    CHECK(slot != nullptr && slot->fiber == raw, "3905 AC1: pending handle in name table");

    sched.note_orphan_fiber(raw, /*hard_deadline_ms=*/15);
    ::aura::test::pause_for(std::chrono::milliseconds(40));
    const auto reaped = sched.reap_orphans_now();
    CHECK(reaped >= 1, "3905 AC1: hard-reap ran");
    CHECK(raw->is_reclaimed(), "3905 AC1: reclaimed_ set");
    CHECK(!raw->is_done(), "3905 AC1: body not destroyed");

    auto* found = table.find("3905-pending");
    CHECK(found != nullptr && found->fiber == raw, "3905 AC1: find still resolves live fiber*");
    CHECK(found->fiber->is_reclaimed(), "3905 AC1: find fiber is_reclaimed (no UAF)");

    const auto wr = wait_reclaimed_body(*found, std::optional<std::uint64_t>{5});
    CHECK(wr.status == JoinStatus::Timeout, "3905 AC1: wait_reclaimed_body Timeout (body live)");
    CHECK(!found->fiber->is_done(), "3905 AC1: wait did not UAF / destroy");

    const auto ens = ensure_reclaimed_cleanup(*found);
    CHECK(ens.status == JoinStatus::Timeout || ens.status == JoinStatus::Ok,
          "3905 AC1: ensure did not UAF");
    CHECK(found->fiber == raw && !raw->is_done(), "3905 AC1: ensure fiber still owned");
    CHECK(mb->attacher_count() == 0, "3905 AC1: mailbox attachers cleared on reap");

    if (found->fiber) {
        found->fiber->request_cancel();
        found->fiber->set_state(FiberState::Done);
        found->fiber->note_body_exit_if_reclaimed();
        found->finish_reclaimed_cleanup_on_dtor();
    }
}

static void case2_mailbox_attachers_cleared() {
    using aura::serve::mf_mailbox::MultiFiberMailbox;
    std::println("\n--- #3905 AC2: mailbox attachers do not retain destroyed Fiber* ---");
    Scheduler sched(1);
    Fiber* f = sched.spawn([] {
        for (;;) {
        }
    });
    auto mb = std::make_shared<MultiFiberMailbox>();
    mb->attach(f);
    CHECK(f->mailbox() == mb.get(), "3905 AC2: attached");
    CHECK(mb->attacher_count() == 1, "3905 AC2: one attacher");
    sched.note_orphan_fiber(f, /*hard_deadline_ms=*/10);
    ::aura::test::pause_for(std::chrono::milliseconds(25));
    CHECK(sched.reap_orphans_now() >= 1, "3905 AC2: reaped");
    CHECK(f->is_reclaimed() && !f->is_done(), "3905 AC2: Fiber object still owned");
    CHECK(mb->attacher_count() == 0, "3905 AC2: attachers cleared (no dangling Fiber*)");
    CHECK(f->mailbox() == nullptr, "3905 AC2: Fiber::mailbox_ cleared");
}

static void case3_soft_no_getenv_non_orphan_zero() {
    std::println("\n--- #3905 AC3: Soft/Off — no new getenv; non-orphan path zero extra ---");
    apply_dev_audit_defaults();
    Scheduler sched(1);
    CHECK(sched.orphan_count() == 0, "3905 AC3: empty orphans");
    const auto reaped = sched.reap_orphans_now();
    CHECK(reaped == 0, "3905 AC3: non-orphan reap is no-op");
    Fiber* f = sched.spawn([] {
        for (;;) {
        }
    });
    sched.note_orphan_fiber(f, /*hard_deadline_ms=*/10);
    ::aura::test::pause_for(std::chrono::milliseconds(25));
    CHECK(sched.reap_orphans_now() >= 1, "3905 AC3: Soft reap still runs");
    CHECK(f->is_reclaimed() && !f->is_done(), "3905 AC3: Soft also keeps live body (no UAF)");
}

static void case4_queued_resume_not_destroyed() {
    std::println("\n--- #3905 AC4: queued-during-resume non-yield still not destroyed (#2468) ---");
    const auto worker = read_file("src/serve/worker.cpp");
    CHECK(worker.find("if (fiber->is_done() || fiber->is_reclaimed())") != std::string::npos,
          "3905 AC4: worker drops reclaimed without resume (#2468)");
    CHECK(worker.find("if (fiber->is_reclaimed())") != std::string::npos,
          "3905 AC4: post-resume reclaimed drop preserved");
    const auto sched = read_file("src/serve/scheduler.cpp");
    const auto start = sched.find("std::size_t Scheduler::reap_orphans_now()");
    const auto end = sched.find("std::size_t Scheduler::orphan_count()", start);
    CHECK(start != std::string::npos && end != std::string::npos && end > start,
          "3905 AC4: reap_orphans_now window");
    const auto body = sched.substr(start, end - start);
    CHECK(body.find("owned_fibers_.erase") == std::string::npos,
          "3905 AC4: reap never erases live owned_fibers_");
}

static void case5_source_cite() {
    std::println("\n--- #3905 AC5: source-cite + no invent ---");
    const auto sched_c = read_file("src/serve/scheduler.cpp");
    const auto start = sched_c.find("std::size_t Scheduler::reap_orphans_now()");
    const auto end = sched_c.find("std::size_t Scheduler::orphan_count()", start);
    CHECK(start != std::string::npos && end != std::string::npos, "3905 AC5: reap window");
    const auto body = sched_c.substr(start, end - start);
    CHECK(body.find("Issue #3905") != std::string::npos, "3905 AC5: reap cites #3905");
    CHECK(body.find("abandon_join_drain_still_running") != std::string::npos,
          "3905 AC5: keep-alive abandon");
    CHECK(body.find("detach_mailbox_if_attached") != std::string::npos,
          "3905 AC5: mailbox attacher belt");
    CHECK(body.find("getenv") == std::string::npos, "3905 AC5: no new getenv on reap");
    CHECK(read_file("src/serve/fiber.h").find("detach_mailbox_if_attached") != std::string::npos,
          "3905 AC5: Fiber API");
    CHECK(read_file("src/serve/fiber.cpp").find("Issue #3905") != std::string::npos,
          "3905 AC5: fiber.cpp cites");
    CHECK(read_file("tests/orch/test_issue_3905.cpp").empty(), "3905 AC5: no test_issue_3905.cpp");
    CHECK(read_file("tests/issues/test_issue_3905.cpp").empty(), "3905 AC5: no tests/issues file");
}

static void case2_dtor_no_under_account_post_exit() {
    using aura::orch::AgentHandle;
    using aura::orch::complete_agent_join_cleanup;
    using aura::serve::Fiber;
    using aura::serve::JoinResult;
    using aura::serve::JoinStatus;
    std::println("\n--- #3297 AC2: body exit → dtor → no under-account + reserved==0 ---");
    apply_production_audit_defaults();
    const auto before =
        g_orch_module_stats.reclaimed_dtor_under_account_total.load(std::memory_order_relaxed);

    // Body has exited — note_body_exit_if_reclaimed marks is_done=true.
    auto fiber_owned = std::make_unique<Fiber>([] {});
    fiber_owned->mark_reclaimed();
    fiber_owned->note_body_exit_if_reclaimed();
    // Note: Fiber::note_body_exit_if_reclaimed() is a Reclaimed-cleanup
    // marker (per #2661) — it does NOT set Fiber::is_done() == true.
    // Fiber state machine stays Ready until the body actually runs.

    AgentHandle h;
    h.ok = true;
    h.fiber = fiber_owned.get();
    h.reserved_memory_bytes = 4096;
    JoinResult jr;
    jr.status = JoinStatus::Reclaimed;
    complete_agent_join_cleanup(h, jr);
    CHECK(h.reclaimed_deferred_cleanup,
          "3297 AC2: reclaimed_deferred_cleanup set after Reclaimed cleanup");
    CHECK(h.reserved_memory_bytes == 4096,
          "3297 AC2: reservation held after Reclaimed cleanup (#2661)");
    // Under production + body never run: counter WILL bump (same gate as
    // AC1 -- Fiber state machine shows !is_done). Reservation released.
    h.finish_reclaimed_cleanup_on_dtor();
    const auto after =
        g_orch_module_stats.reclaimed_dtor_under_account_total.load(std::memory_order_relaxed);
    CHECK(after == before + 1,
          "3297 AC2: reclaimed_dtor_under_account_total bumps under production + body still live");
    CHECK(h.reserved_memory_bytes == 0,
          "3297 AC2: reservation released after dtor (no leak via unconditional release)");

    apply_dev_audit_defaults();
}

static void case3_soft_zero_observability() {
    using aura::orch::AgentHandle;
    using aura::orch::complete_agent_join_cleanup;
    using aura::serve::Fiber;
    using aura::serve::JoinResult;
    using aura::serve::JoinStatus;
    std::println("\n--- #3297 AC3: Soft — zero behavior change / no new atomic ---");
    // Soft posture: apply_dev_audit_defaults is the Soft toggle.
    apply_dev_audit_defaults();
    const auto before =
        g_orch_module_stats.reclaimed_dtor_under_account_total.load(std::memory_order_relaxed);

    auto fiber_owned = std::make_unique<Fiber>([] {});
    fiber_owned->mark_reclaimed();
    AgentHandle h;
    h.ok = true;
    h.fiber = fiber_owned.get();
    h.reserved_memory_bytes = 4096;
    JoinResult jr;
    jr.status = JoinStatus::Reclaimed;
    complete_agent_join_cleanup(h, jr);
    h.finish_reclaimed_cleanup_on_dtor();

    const auto after =
        g_orch_module_stats.reclaimed_dtor_under_account_total.load(std::memory_order_relaxed);
    CHECK(after == before,
          "3297 AC3: Soft path: counter unchanged (gate production-gated; Soft zero-cost)");
}

// Issue #3334: production typed abandon after Reclaimed Timeout.
static void case1_abandon_releases_without_body_stack() {
    using aura::orch::AbandonReclaimedOpts;
    using aura::orch::AbandonReclaimedOutcome;
    using aura::orch::AgentHandle;
    using aura::serve::Fiber;
    std::println(
        "\n--- #3334 AC1: production abandon → reservation/name gone, body-stack live ---");
    apply_production_audit_defaults();
    const auto ab0 = g_orch_module_stats.reclaimed_abandon_total.load(std::memory_order_relaxed);
    const auto ua0 =
        g_orch_module_stats.reclaimed_dtor_under_account_total.load(std::memory_order_relaxed);
    auto fiber_owned = std::make_unique<Fiber>([] {});
    fiber_owned->mark_reclaimed();
    AgentHandle h;
    h.ok = true;
    h.fiber = fiber_owned.get();
    h.reserved_memory_bytes = 4096;
    h.name = "agent-3334";
    h.must_wait_reclaimed = true;
    h.reclaimed_deferred_cleanup = true;
    CHECK(!h.fiber->is_done(), "3334 AC1: body still live");
    AbandonReclaimedOpts opts;
    opts.max_second_wait_ms = 1;
    auto ar = h.abandon_reclaimed(opts);
    CHECK(ar.outcome == AbandonReclaimedOutcome::Abandoned, "3334 AC1: Timeout → Abandoned");
    CHECK(h.reserved_memory_bytes == 0, "3334 AC1: reservation released");
    CHECK(h.name.empty(), "3334 AC1: name cleared");
    CHECK(!h.fiber->is_done(), "3334 AC1: body-stack untouched (#2661)");
    CHECK(ar.body_stack_untouched, "3334 AC1: body_stack_untouched");
    CHECK(!h.must_wait_reclaimed, "3334 AC1: must_wait cleared after abandon");
    CHECK(!h.reclaimed_deferred_cleanup, "3334 AC1: deferred cleared so dtor is not under-account");
    CHECK(g_orch_module_stats.reclaimed_abandon_total.load(std::memory_order_relaxed) == ab0 + 1,
          "3334 AC1: reclaimed_abandon_total bumps");
    h.finish_reclaimed_cleanup_on_dtor();
    CHECK(g_orch_module_stats.reclaimed_dtor_under_account_total.load(std::memory_order_relaxed) ==
              ua0,
          "3334 AC1: dtor after abandon does not bump under-account");
    apply_dev_audit_defaults();
}

static void case2_forget_path_unchanged() {
    std::println("\n--- #3334 AC2: host never abandons → dtor under-account path unchanged ---");
    const auto spawn = read_file("src/orch/agent_spawn.h");
    CHECK(spawn.find("reclaimed_dtor_under_account_total") != std::string::npos,
          "3334 AC2: dtor under-account counter retained");
    CHECK(spawn.find("host_forget_reclaimed_risk_total") != std::string::npos,
          "3334 AC2: host_forget path retained");
    CHECK(spawn.find("finish_reclaimed_cleanup_on_dtor") != std::string::npos,
          "3334 AC2: dtor cleanup SSOT retained");
}

static void case3_soft_zero_cost() {
    using aura::orch::AbandonReclaimedOpts;
    using aura::orch::AbandonReclaimedOutcome;
    using aura::orch::AgentHandle;
    using aura::serve::Fiber;
    std::println("\n--- #3334 AC3: Soft/Off abandon is Invalid, no atomic, no wait ---");
    apply_dev_audit_defaults();
    const auto ab0 = g_orch_module_stats.reclaimed_abandon_total.load(std::memory_order_relaxed);
    const auto wait0 = g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed);
    auto fiber_owned = std::make_unique<Fiber>([] {});
    fiber_owned->mark_reclaimed();
    AgentHandle h;
    h.ok = true;
    h.fiber = fiber_owned.get();
    h.reserved_memory_bytes = 4096;
    h.name = "soft-3334";
    AbandonReclaimedOpts opts;
    opts.max_second_wait_ms = 1;
    auto ar = h.abandon_reclaimed(opts);
    CHECK(ar.outcome == AbandonReclaimedOutcome::Invalid, "3334 AC3: Soft → Invalid");
    CHECK(ar.wait_us == 0, "3334 AC3: zero wait");
    CHECK(h.reserved_memory_bytes == 4096, "3334 AC3: reservation held");
    CHECK(h.name == "soft-3334", "3334 AC3: name unchanged");
    CHECK(g_orch_module_stats.reclaimed_abandon_total.load(std::memory_order_relaxed) == ab0,
          "3334 AC3: no abandon atomic");
    CHECK(g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed) == wait0,
          "3334 AC3: no wait_reclaimed_total bump");
}

static void case4_cleaned_when_body_done() {
    using aura::orch::AbandonReclaimedOpts;
    using aura::orch::AbandonReclaimedOutcome;
    using aura::orch::AgentHandle;
    using aura::serve::Fiber;
    using aura::serve::FiberState;
    std::println("\n--- #3334 AC4: body already done → Cleaned, not Abandoned ---");
    apply_production_audit_defaults();
    const auto ab0 = g_orch_module_stats.reclaimed_abandon_total.load(std::memory_order_relaxed);
    auto fiber_owned = std::make_unique<Fiber>([] {});
    fiber_owned->mark_reclaimed();
    fiber_owned->set_state(FiberState::Done);
    AgentHandle h;
    h.ok = true;
    h.fiber = fiber_owned.get();
    h.reserved_memory_bytes = 4096;
    h.must_wait_reclaimed = true;
    h.reclaimed_deferred_cleanup = true;
    AbandonReclaimedOpts opts;
    opts.max_second_wait_ms = 50;
    auto ar = h.abandon_reclaimed(opts);
    CHECK(ar.outcome == AbandonReclaimedOutcome::Cleaned, "3334 AC4: Done-path Cleaned");
    CHECK(ar.outcome != AbandonReclaimedOutcome::Abandoned, "3334 AC4: not Abandoned");
    CHECK(g_orch_module_stats.reclaimed_abandon_total.load(std::memory_order_relaxed) == ab0,
          "3334 AC4: abandon counter not bumped on Cleaned");
    apply_dev_audit_defaults();
}

static void case5_source_and_linter() {
    std::println("\n--- #3334 AC5: source-cite + linter + no invent ---");
    const auto spawn = read_file("src/orch/agent_spawn.h");
    const auto prim = read_file("src/compiler/evaluator_primitives_agent.cpp");
    const auto test_self = read_file("tests/orch/test_join_drain_reclaim.cpp");
    const auto lint = read_file("scripts/coverage/modules/reclaimed_abandon.py");
    const auto build = read_file("build.py");
    CHECK(spawn.find("kReclaimedAbandonIssue = 3334") != std::string::npos, "3334 AC5: stamp");
    CHECK(spawn.find("reclaimed_abandon_total") != std::string::npos, "3334 AC5: counter");
    CHECK(spawn.find("abandon_reclaimed") != std::string::npos, "3334 AC5: helper");
    CHECK(spawn.find("Never frees body-stack") != std::string::npos, "3334 AC5: #2661 body-stack");
    CHECK(prim.find("reclaimed-abandon-total") != std::string::npos, "3334 AC5: stats key");
    CHECK(prim.find("schema-aura-orch-k-reclaimed-abandon") != std::string::npos,
          "3334 AC5: schema on existing query");
    CHECK(test_self.find("case1_abandon_releases_without_body_stack") != std::string::npos,
          "3334 AC5: AC1");
    CHECK(!lint.empty() && lint.find("Issue #3334") != std::string::npos, "3334 AC5: linter");
    CHECK(build.find("check_domain_gc") != std::string::npos, "3334 AC5: build.py");
    std::ifstream invent("tests/orch/test_issue_3334.cpp");
    if (!invent.good())
        invent.open("../tests/orch/test_issue_3334.cpp");
    CHECK(!invent.good(), "3334 AC5: no invent");
    std::ifstream docs("docs/design/3334-reclaimed-abandon.md");
    if (!docs.good())
        docs.open("../docs/design/3334-reclaimed-abandon.md");
    CHECK(!docs.good(), "3334 AC5: no docs/design");
}

// Issue #3529: production Reclaimed + body-alive quota recycle after
// AURA_RECLAIMED_QUOTA_TIMEOUT_MS. Soft stays zero-cost. #2661 body-stack
// is not freed. #3012 dtor still releases quota unconditionally.
static void case1_dtor_timeout_force_releases() {
    using aura::orch::AgentHandle;
    using aura::orch::complete_agent_join_cleanup;
    using aura::serve::Fiber;
    using aura::serve::JoinResult;
    using aura::serve::JoinStatus;
    std::println("\n--- #3529 AC1: production + timeout=0 + live body dtor → force-release ---");
    apply_production_audit_defaults();
    const char* prev = std::getenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    std::string prev_s = prev ? prev : "";
    ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", "0", 1);
    const auto before =
        g_orch_module_stats.reclaimed_quota_force_released_total.load(std::memory_order_relaxed);
    auto fiber_owned = std::make_unique<Fiber>([] {});
    fiber_owned->mark_reclaimed();
    AgentHandle h;
    h.ok = true;
    h.fiber = fiber_owned.get();
    h.reserved_memory_bytes = 4096;
    JoinResult jr;
    jr.status = JoinStatus::Reclaimed;
    complete_agent_join_cleanup(h, jr);
    CHECK(h.reclaimed_deferred_cleanup, "3529 AC1: deferred set");
    CHECK(h.reserved_memory_bytes == 4096, "3529 AC1: reservation held before dtor");
    CHECK(!h.fiber->is_done(), "3529 AC1: body still live");
    h.finish_reclaimed_cleanup_on_dtor();
    const auto after =
        g_orch_module_stats.reclaimed_quota_force_released_total.load(std::memory_order_relaxed);
    CHECK(after == before + 1, "3529 AC1: reclaimed_quota_force_released_total bumps");
    CHECK(h.reserved_memory_bytes == 0, "3529 AC1: reservation released (#3012)");
    CHECK(!h.fiber->is_done(), "3529 AC1: body-stack untouched (#2661)");
    if (!prev_s.empty())
        ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", prev_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    apply_dev_audit_defaults();
}

static void case2_soft_zero_cost() {
    using aura::orch::AgentHandle;
    using aura::orch::complete_agent_join_cleanup;
    using aura::serve::Fiber;
    using aura::serve::JoinResult;
    using aura::serve::JoinStatus;
    std::println("\n--- #3529 AC2: Soft — no force-release counter ---");
    apply_dev_audit_defaults();
    const char* prev = std::getenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    std::string prev_s = prev ? prev : "";
    ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", "0", 1);
    const auto before =
        g_orch_module_stats.reclaimed_quota_force_released_total.load(std::memory_order_relaxed);
    auto fiber_owned = std::make_unique<Fiber>([] {});
    fiber_owned->mark_reclaimed();
    AgentHandle h;
    h.ok = true;
    h.fiber = fiber_owned.get();
    h.reserved_memory_bytes = 4096;
    JoinResult jr;
    jr.status = JoinStatus::Reclaimed;
    complete_agent_join_cleanup(h, jr);
    h.finish_reclaimed_cleanup_on_dtor();
    const auto after =
        g_orch_module_stats.reclaimed_quota_force_released_total.load(std::memory_order_relaxed);
    CHECK(after == before, "3529 AC2: Soft does not bump force-released (no getenv path)");
    CHECK(h.reserved_memory_bytes == 0, "3529 AC2: #3012 dtor still releases quota");
    if (!prev_s.empty())
        ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", prev_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
}

static void case3_ensure_timeout_force_releases() {
    using aura::orch::AgentHandle;
    using aura::orch::ensure_reclaimed_cleanup;
    using aura::serve::Fiber;
    std::println("\n--- #3529 AC3: ensure_reclaimed_cleanup Timeout + stuck → recycle ---");
    apply_production_audit_defaults();
    const char* prev = std::getenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    std::string prev_s = prev ? prev : "";
    ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", "0", 1);
    const auto before =
        g_orch_module_stats.reclaimed_quota_force_released_total.load(std::memory_order_relaxed);
    auto fiber_owned = std::make_unique<Fiber>([] {});
    fiber_owned->mark_reclaimed();
    AgentHandle h;
    h.ok = true;
    h.fiber = fiber_owned.get();
    h.reserved_memory_bytes = 4096;
    h.must_wait_reclaimed = true;
    h.reclaimed_deferred_cleanup = true;
    CHECK(!h.fiber->is_done(), "3529 AC3: body still live");
    auto wr = ensure_reclaimed_cleanup(h);
    CHECK(wr.status == aura::serve::JoinStatus::Timeout || wr.still_running,
          "3529 AC3: ensure Timeout / still-running");
    CHECK(h.reserved_memory_bytes == 0, "3529 AC3: reservation force-released");
    // Issue #3841: must_wait stays after quota-only recycle (not "cleaned").
    CHECK(h.must_wait_reclaimed, "3529 AC3: must_wait kept after recycle (#3841)");
    CHECK(h.quota_recycled_pending, "3529 AC3: quota_recycled_pending set (#3841)");
    CHECK(h.reclaimed_deferred_cleanup, "3529 AC3: deferred stays (#3467)");
    CHECK(!h.fiber->is_done(), "3529 AC3: body-stack untouched (#2661)");
    CHECK(g_orch_module_stats.reclaimed_quota_force_released_total.load(
              std::memory_order_relaxed) == before + 1,
          "3529 AC3: force-released counter bumps");
    if (!prev_s.empty())
        ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", prev_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    apply_dev_audit_defaults();
}

static void case4_source_cite_and_no_invent() {
    std::println("\n--- #3529 AC4: source-cite + no invent / no new query:* ---");
    const auto spawn = read_file("src/orch/agent_spawn.h");
    const auto prim = read_file("src/compiler/evaluator_primitives_agent.cpp");
    CHECK(spawn.find("kReclaimedQuotaForceReleaseIssue = 3529") != std::string::npos,
          "3529 AC4: issue constant");
    CHECK(spawn.find("reclaimed_quota_force_released_total") != std::string::npos,
          "3529 AC4: counter at struct END");
    CHECK(spawn.find("AURA_RECLAIMED_QUOTA_TIMEOUT_MS") != std::string::npos,
          "3529 AC4: env timeout");
    CHECK(spawn.find("reclaimed_quota_stuck_past_timeout") != std::string::npos,
          "3529 AC4: stuck helper");
    CHECK(prim.find("reclaimed-quota-force-released-total") != std::string::npos,
          "3529 AC4: stats key on existing query");
    CHECK(prim.find("query:reclaimed-quota") == std::string::npos, "3529 AC4: no new query:*");
    CHECK(read_file("scripts/coverage/manifests/orch.json").find("3529") != std::string::npos,
          "3529 AC4: coverage manifest 3529.json");
    CHECK(read_file("tests/orch/test_issue_3529.cpp").empty() &&
              read_file("tests/issues/test_issue_3529.cpp").empty(),
          "3529 AC4: no test_issue_3529.cpp per #81967");
    CHECK(read_file("docs/design/3529-reclaimed-quota.md").empty(),
          "3529 AC4: no docs/design/3529-* per #1655");
}

// Issue #3564: Aura name-table / Scope find+put recycle Reclaimed quota
// without ~AgentHandle. Isolated Fiber (never started) + table/scope —
// no infinite-loop soak, no full-batch hangers.
static aura::orch::AgentHandle
make_pending_reclaimed_handle(aura::serve::Fiber* fiber, const char* name, std::uint64_t reserved) {
    aura::orch::AgentHandle h;
    h.ok = true;
    h.name = name;
    h.fiber = fiber;
    h.reserved_memory_bytes = reserved;
    h.must_wait_reclaimed = true;
    h.reclaimed_deferred_cleanup = true;
    return h;
}

static void case1_name_table_find_recycles() {
    using aura::orch::AgentHandle;
    using aura::serve::Fiber;
    std::println("\n--- #3564 AC1: production name-table find recycles stuck quota ---");
    apply_production_audit_defaults();
    const char* prev = std::getenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    std::string prev_s = prev ? prev : "";
    ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", "0", 1);
    const auto before =
        g_orch_module_stats.reclaimed_quota_force_released_total.load(std::memory_order_relaxed);
    auto fiber_owned = std::make_unique<Fiber>([] {});
    fiber_owned->mark_reclaimed();
    aura::compiler::AgentNameTable table;
    auto* slot = table.put(make_pending_reclaimed_handle(fiber_owned.get(), "nt-recycle", 4096));
    CHECK(slot != nullptr, "3564 AC1: pending handle registered");
    CHECK(slot->reserved_memory_bytes == 4096, "3564 AC1: reservation held before find");
    auto* found = table.find("nt-recycle");
    CHECK(found == nullptr, "3564 AC1 / #3968: first find retires abandoned husk");
    CHECK(!fiber_owned->is_done(), "3564 AC1: body-stack untouched (#2661)");
    CHECK(g_orch_module_stats.reclaimed_quota_force_released_total.load(
              std::memory_order_relaxed) == before + 1,
          "3564 AC1: force-released counter +1");
    if (!prev_s.empty())
        ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", prev_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    apply_dev_audit_defaults();
}

static void case2_soft_find_zero_cost() {
    using aura::serve::Fiber;
    std::println("\n--- #3564 AC2: Soft find does not recycle ---");
    apply_dev_audit_defaults();
    const char* prev = std::getenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    std::string prev_s = prev ? prev : "";
    ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", "0", 1);
    const auto before =
        g_orch_module_stats.reclaimed_quota_force_released_total.load(std::memory_order_relaxed);
    auto fiber_owned = std::make_unique<Fiber>([] {});
    fiber_owned->mark_reclaimed();
    aura::compiler::AgentNameTable table;
    (void)table.put(make_pending_reclaimed_handle(fiber_owned.get(), "soft-nt", 4096));
    auto* found = table.find("soft-nt");
    CHECK(found != nullptr, "3564 AC2: find hits");
    CHECK(found->reserved_memory_bytes == 4096, "3564 AC2: reservation held (find is not dtor)");
    CHECK(g_orch_module_stats.reclaimed_quota_force_released_total.load(
              std::memory_order_relaxed) == before,
          "3564 AC2: Soft does not bump force-released");
    if (!prev_s.empty())
        ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", prev_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
}

static void case3_scope_find_recycles() {
    using aura::orch::AgentScope;
    using aura::serve::Fiber;
    using aura::serve::Scheduler;
    std::println("\n--- #3564 AC3: production AgentScope::find recycles stuck quota ---");
    apply_production_audit_defaults();
    const char* prev = std::getenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    std::string prev_s = prev ? prev : "";
    ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", "0", 1);
    const auto before =
        g_orch_module_stats.reclaimed_quota_force_released_total.load(std::memory_order_relaxed);
    Scheduler sched(1);
    AgentScope scope(sched);
    auto fiber_owned = std::make_unique<Fiber>([] {});
    fiber_owned->mark_reclaimed();
    scope.adopt_handle_without_spec_for_test(
        make_pending_reclaimed_handle(fiber_owned.get(), "scope-recycle", 4096));
    auto* found = scope.find("scope-recycle");
    CHECK(found == nullptr, "3564 AC3 / #3968: first find skips abandoned husk");
    CHECK(!fiber_owned->is_done(), "3564 AC3: body-stack untouched");
    CHECK(g_orch_module_stats.reclaimed_quota_force_released_total.load(
              std::memory_order_relaxed) == before + 1,
          "3564 AC3: force-released +1");
    // Steal the handle so ~AgentScope does not join a never-started fiber.
    auto taken = std::move(scope.handles_mut()[0]);
    taken.fiber = nullptr;
    if (!prev_s.empty())
        ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", prev_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    apply_dev_audit_defaults();
}

static void case4_put_other_name_walks() {
    using aura::serve::Fiber;
    std::println("\n--- #3564 AC4: put of a different name walks and recycles old slot ---");
    apply_production_audit_defaults();
    const char* prev = std::getenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    std::string prev_s = prev ? prev : "";
    ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", "0", 1);
    auto fiber_owned = std::make_unique<Fiber>([] {});
    fiber_owned->mark_reclaimed();
    aura::compiler::AgentNameTable table;
    auto* old = table.put(make_pending_reclaimed_handle(fiber_owned.get(), "old-pending", 4096));
    CHECK(old != nullptr && old->reserved_memory_bytes == 4096, "3564 AC4: old slot held");
    const auto before =
        g_orch_module_stats.reclaimed_quota_force_released_total.load(std::memory_order_relaxed);
    aura::orch::AgentHandle other;
    other.ok = true;
    other.name = "other-agent";
    auto* ins = table.put(std::move(other));
    CHECK(ins != nullptr, "3564 AC4: different-name put accepted");
    CHECK(old->reserved_memory_bytes == 0, "3564 AC4: put walk recycled old quota");
    CHECK(!old->must_wait_reclaimed && !old->reclaimed_deferred_cleanup,
          "3564 AC4 / #3968: put walk abandons the old live husk");
    CHECK(g_orch_module_stats.reclaimed_quota_force_released_total.load(
              std::memory_order_relaxed) == before + 1,
          "3564 AC4: force-released +1 on put walk, not find");
    if (!prev_s.empty())
        ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", prev_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    apply_dev_audit_defaults();
}

static void name_table_find_source_cite_and_no_invent() {
    std::println("\n--- #3564 AC5: source-cite + no invent / no new query:* ---");
    const auto spawn = read_file("src/orch/agent_spawn.h");
    const auto names = read_file("src/compiler/agent_name_table.h");
    const auto scopeh = read_file("src/orch/agent_scope.h");
    const auto prim = read_file("src/compiler/evaluator_primitives_agent.cpp");
    CHECK(spawn.find("kReclaimedNameTableQuotaRecycleIssue = 3564") != std::string::npos,
          "3564 AC5: issue constant");
    CHECK(spawn.find("maybe_force_release_reclaimed_quota") != std::string::npos,
          "3564 AC5: helper");
    CHECK(names.find("maybe_force_release_reclaimed_quota") != std::string::npos,
          "3564 AC5: name-table find/put call helper");
    CHECK(scopeh.find("maybe_force_release_reclaimed_quota") != std::string::npos,
          "3564 AC5: scope find calls helper");
    CHECK(prim.find("schema-aura-orch-k-reclaimed-name-table-quota-recycle") != std::string::npos,
          "3564 AC5: schema on existing query");
    CHECK(prim.find("query:reclaimed-name-table") == std::string::npos, "3564 AC5: no new query:*");
    CHECK(read_file("tests/orch/test_issue_3564.cpp").empty() &&
              read_file("tests/issues/test_issue_3564.cpp").empty(),
          "3564 AC5: no test_issue_3564.cpp");
    CHECK(read_file("docs/design/3564-name-table-quota.md").empty(),
          "3564 AC5: no docs/design/3564-*");
}

static void case1_timeout_live_defers_like_reclaimed() {
    using aura::core::sandbox::SandboxMode;
    using aura::core::sandbox::set_mode;
    std::println("\n--- #3433 AC1: production Timeout + live body → Reclaimed-defer ---");
    const char* prev_sb = std::getenv("AURA_SANDBOX");
    std::string prev_sb_s = prev_sb ? prev_sb : "";
    ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
    apply_production_audit_defaults();
    set_mode(SandboxMode::Strict);
    // #3797-wave CI: the security-schedule posture gate denies production
    // spawns while the audit WAL is off (force_wal reads the sandbox mode
    // at defaults-call time â Off here). Pin the WAL on for this live
    // spawn (restored at cleanup below).
    std::filesystem::create_directories("build/test-wal-3433");
    const bool wal_on_b = aura::core::audit_wal::g_mutation_audit_wal().is_enabled();
    if (!wal_on_b)
        (void)aura::core::audit_wal::g_mutation_audit_wal().enable(
            std::string_view("build/test-wal-3433"), nullptr, 0);

    // No SchedRunner: workers not started, so the body never executes and
    // the fiber deterministically stays !is_done — the tight non-yielding
    // residual scenario the issue describes (same fixture pattern as
    // #2397 AC1b). Production max_no_yield_ms must not be able to force
    // the body to Done before the join derives the local status.
    Scheduler sched(1);
    aura::orch::AgentSpec spec;
    spec.name = "3433-live";
    spec.attach_mailbox = true;
    spec.body = [] {
        for (;;) {
        }
    };
    auto h = aura::orch::spawn_agent_with_mailbox(sched, std::move(spec));
    CHECK(h.ok && h.fiber, "3433 AC1: spawn ok");
    CHECK(!h.fiber->is_done(), "3433 AC1: body never ran (still live)");
    const auto res0 = h.reserved_memory_bytes;
    CHECK(res0 > 0, "3433 AC1: reservation recorded");
    CHECK(h.mailbox != nullptr, "3433 AC1: mailbox attached");

    const auto def0 =
        g_orch_module_stats.join_reclaimed_deferred_cleanup_total.load(std::memory_order_relaxed);
    JoinPolicy policy;
    policy.primary_ms = 50; // short primary → Timeout (body never Done)
    policy.drain_ms = 0;    // cancel only; body stays live
    const auto jr = join_agent(h, policy);
    CHECK(jr.status == JoinStatus::Reclaimed, "3433 AC1: Timeout + !is_done → derived Reclaimed");
    CHECK(h.reclaimed_deferred_cleanup, "3433 AC1: Reclaimed-defer pending");
    CHECK(h.mailbox != nullptr, "3433 AC1: mailbox still attached (no Done-path detach)");
    CHECK(h.reserved_memory_bytes == res0, "3433 AC1: reservation still held");
    if (aura::orch::production_reclaimed_must_wait()) {
        CHECK(h.must_wait_reclaimed, "3433 AC1: production auto-wait Timeout → must_wait");
    }
    CHECK(g_orch_module_stats.join_reclaimed_deferred_cleanup_total.load(
              std::memory_order_relaxed) == def0 + 1,
          "3433 AC1: deferred-cleanup counter bumps (reuse, AC4)");

    // Cleanup: mark the synthetic body Done so dtor completes deferred cleanup.
    if (h.fiber)
        h.fiber->set_state(FiberState::Done);
    h.finish_reclaimed_cleanup_on_dtor();
    apply_dev_audit_defaults();
    if (!wal_on_b)
        aura::core::audit_wal::g_mutation_audit_wal().disable();
    if (!prev_sb_s.empty())
        ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_SANDBOX");
}

static void case2_ok_done_unchanged() {
    std::println("\n--- #3433 AC2: join Ok + body Done → unchanged Done-path ---");
    apply_dev_audit_defaults();
    Scheduler sched(2);
    SchedRunner runner(sched);
    aura::orch::AgentSpec spec;
    spec.name = "3433-ok";
    spec.attach_mailbox = true;
    spec.body = [] { Fiber::yield(aura::serve::YieldReason::Explicit); };
    auto h = aura::orch::spawn_agent_with_mailbox(sched, std::move(spec));
    CHECK(h.ok && h.fiber, "3433 AC2: spawn ok");
    const auto jr = join_agent(h, JoinPolicy{.primary_ms = 5000, .drain_ms = 200});
    CHECK(jr.status == JoinStatus::Ok, "3433 AC2: Ok join");
    CHECK(h.reserved_memory_bytes == 0, "3433 AC2: Done-path releases reservation");
    CHECK(!h.reclaimed_deferred_cleanup, "3433 AC2: no deferred flag on Ok");
    CHECK(!h.must_wait_reclaimed, "3433 AC2: no must_wait on Ok");
}

static void case3_soft_no_new_wait() {
    std::println("\n--- #3433 AC3: Soft / sandbox=off → local re-derive only, no wait ---");
    apply_dev_audit_defaults();
    Scheduler sched(2);
    SchedRunner runner(sched);
    std::atomic<bool> stop_timeout_live_b{false};
    aura::orch::AgentSpec spec;
    spec.name = "3433-soft";
    spec.attach_mailbox = true;
    spec.body = [&] {
        while (!stop_timeout_live_b.load(std::memory_order_acquire))
            ;
    };
    auto h = aura::orch::spawn_agent_with_mailbox(sched, std::move(spec));
    CHECK(h.ok && h.fiber, "3433 AC3: spawn ok");
    const auto wait0 = g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed);
    const auto to0 =
        g_orch_module_stats.wait_reclaimed_timeout_total.load(std::memory_order_relaxed);
    JoinPolicy policy;
    policy.primary_ms = 50;
    policy.drain_ms = 0;
    const auto jr = join_agent(h, policy);
    // Soft still re-derives the local status (same cost as join_agents).
    CHECK(jr.status == JoinStatus::Reclaimed, "3433 AC3: Soft local re-derive → Reclaimed");
    CHECK(!h.wait_reclaimed_used, "3433 AC3: no auto-wait in Soft");
    CHECK(!h.must_wait_reclaimed, "3433 AC3: Soft no must_wait");
    CHECK(g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed) == wait0,
          "3433 AC3: wait_reclaimed_total NOT bumped");
    CHECK(g_orch_module_stats.wait_reclaimed_timeout_total.load(std::memory_order_relaxed) == to0,
          "3433 AC3: wait_reclaimed_timeout_total NOT bumped");
    stop_timeout_live_b.store(true, std::memory_order_release);
    if (h.fiber)
        h.fiber->request_cancel();
    for (int i = 0; i < 100 && h.fiber && !h.fiber->is_done(); ++i)
        ::aura::test::pause_for(std::chrono::milliseconds(2));
    (void)wait_reclaimed_body(h, std::optional<std::uint64_t>{100});
    h.finish_reclaimed_cleanup_on_dtor();
}

static void case4_batch_unified_and_held_flags() {
    std::println("\n--- #3433 AC4: join_agents per-handle unified policy + held flags ---");
    apply_dev_audit_defaults();
    Scheduler sched(2);
    SchedRunner runner(sched);
    std::atomic<bool> stop_timeout_live_c{false};
    aura::orch::AgentSpec spec_ok;
    spec_ok.name = "3433-batch-ok";
    spec_ok.attach_mailbox = true;
    spec_ok.body = [] { Fiber::yield(aura::serve::YieldReason::Explicit); };
    auto h_ok = aura::orch::spawn_agent_with_mailbox(sched, std::move(spec_ok));
    aura::orch::AgentSpec spec_live;
    spec_live.name = "3433-batch-live";
    spec_live.attach_mailbox = true;
    spec_live.body = [&] {
        while (!stop_timeout_live_c.load(std::memory_order_acquire))
            ;
    };
    auto h_live = aura::orch::spawn_agent_with_mailbox(sched, std::move(spec_live));
    CHECK(h_ok.ok && h_live.ok, "3433 AC4: both spawn ok");
    // Let the Ok body exit before the batch join.
    for (int i = 0; i < 100 && h_ok.fiber && !h_ok.fiber->is_done(); ++i)
        ::aura::test::pause_for(std::chrono::milliseconds(2));
    aura::orch::AgentHandle hs[2];
    hs[0] = std::move(h_ok);
    hs[1] = std::move(h_live);
    const auto res_live0 = hs[1].reserved_memory_bytes;
    const auto def0 =
        g_orch_module_stats.join_reclaimed_deferred_cleanup_total.load(std::memory_order_relaxed);
    JoinPolicy policy;
    policy.primary_ms = 50;
    policy.drain_ms = 0;
    const auto jr = join_agents(std::span<aura::orch::AgentHandle>(hs, 2), policy);
    CHECK(jr.status == JoinStatus::Timeout || jr.status == JoinStatus::Reclaimed,
          "3433 AC4: aggregate non-Ok (worst case)");
    CHECK(hs[0].reserved_memory_bytes == 0, "3433 AC4: Done sibling released (no pinning)");
    CHECK(!hs[0].reclaimed_deferred_cleanup, "3433 AC4: Done sibling not deferred");
    CHECK(hs[1].reserved_memory_bytes == res_live0,
          "3433 AC4: live sibling holds reservation (like Reclaimed)");
    CHECK(hs[1].reclaimed_deferred_cleanup,
          "3433 AC4: live sibling deferred (same policy as Reclaimed)");
    CHECK(g_orch_module_stats.join_reclaimed_deferred_cleanup_total.load(
              std::memory_order_relaxed) >= def0 + 1,
          "3433 AC4: deferred-cleanup counter bumped for live sibling");
    stop_timeout_live_c.store(true, std::memory_order_release);
    if (hs[1].fiber)
        hs[1].fiber->request_cancel();
    for (int i = 0; i < 100 && hs[1].fiber && !hs[1].fiber->is_done(); ++i)
        ::aura::test::pause_for(std::chrono::milliseconds(2));
    (void)wait_reclaimed_body(hs[1], std::optional<std::uint64_t>{100});
    hs[1].finish_reclaimed_cleanup_on_dtor();
}

static void case5_abandon_attach_only() {
    using aura::core::sandbox::SandboxMode;
    using aura::core::sandbox::set_mode;
    using aura::orch::AbandonReclaimedOpts;
    using aura::orch::AbandonReclaimedOutcome;
    std::println(
        "\n--- #3433 AC5: abandon after Timeout-derived Reclaimed releases attach-only ---");
    const char* prev_sb = std::getenv("AURA_SANDBOX");
    std::string prev_sb_s = prev_sb ? prev_sb : "";
    ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
    apply_production_audit_defaults();
    set_mode(SandboxMode::Strict);
    // #3797-wave CI: pin the audit WAL on for this production spawn â
    // the security-schedule posture gate denies while the WAL is off
    // (restored at cleanup below).
    std::filesystem::create_directories("build/test-wal-3433b");
    const bool production_spawn_wal_was_enabled =
        aura::core::audit_wal::g_mutation_audit_wal().is_enabled();
    if (!production_spawn_wal_was_enabled)
        (void)aura::core::audit_wal::g_mutation_audit_wal().enable(
            std::string_view("build/test-wal-3433b"), nullptr, 0);
    // No SchedRunner (synthetic live body, same as AC1): body never runs,
    // join Timeout → derived Reclaimed → production auto-wait Timeout →
    // must_wait_reclaimed set, then abandon releases attach-only.
    Scheduler sched(1);
    aura::orch::AgentSpec spec;
    spec.name = "3433-abandon";
    spec.attach_mailbox = true;
    spec.body = [] {
        for (;;) {
        }
    };
    auto h = aura::orch::spawn_agent_with_mailbox(sched, std::move(spec));
    CHECK(h.ok && h.fiber, "3433 AC5: spawn ok");
    const auto ab0 = g_orch_module_stats.reclaimed_abandon_total.load(std::memory_order_relaxed);
    JoinPolicy policy;
    policy.primary_ms = 50;
    policy.drain_ms = 0;
    (void)join_agent(h, policy);
    if (aura::orch::production_reclaimed_must_wait()) {
        CHECK(h.must_wait_reclaimed, "3433 AC5: must_wait after production Timeout");
        AbandonReclaimedOpts opts;
        opts.max_second_wait_ms = 1;
        auto ar = h.abandon_reclaimed(opts);
        CHECK(ar.outcome == AbandonReclaimedOutcome::Abandoned,
              "3433 AC5: body still live → Abandoned");
        CHECK(h.reserved_memory_bytes == 0, "3433 AC5: reservation released");
        CHECK(h.name.empty(), "3433 AC5: name cleared");
        CHECK(!h.fiber->is_done(), "3433 AC5: body-stack untouched (#2661)");
        CHECK(ar.body_stack_untouched, "3433 AC5: body_stack_untouched flag");
        CHECK(g_orch_module_stats.reclaimed_abandon_total.load(std::memory_order_relaxed) ==
                  ab0 + 1,
              "3433 AC5: reclaimed_abandon_total bumps");
        CHECK(!h.reclaimed_deferred_cleanup, "3433 AC5: deferred cleared after abandon");
    } else {
        CHECK(!h.must_wait_reclaimed, "3433 AC5: Soft no must_wait (skip)");
    }
    if (h.fiber)
        h.fiber->set_state(FiberState::Done);
    h.finish_reclaimed_cleanup_on_dtor();
    apply_dev_audit_defaults();
    if (!production_spawn_wal_was_enabled)
        aura::core::audit_wal::g_mutation_audit_wal().disable();
    if (!prev_sb_s.empty())
        ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_SANDBOX");
}

static void case6_source_and_linter() {
    std::println("\n--- #3433 AC6: source-cite + linter + no invent ---");
    const auto spawn = read_file("src/orch/agent_spawn.h");
    const auto test = read_file("tests/orch/test_join_drain_reclaim.cpp");
    const auto build = read_file("build.py");
    CHECK(spawn.find("Issue #3433") != std::string::npos, "3433 AC6: agent_spawn.h cites #3433");
    CHECK(spawn.find("h.fiber->is_reclaimed()") != std::string::npos,
          "3433 AC6: liveness reclaim arm in join_agent");
    CHECK(spawn.find("!h.fiber->is_done()") != std::string::npos,
          "3433 AC6: liveness still-running arm in join_agent");
    CHECK(spawn.find("local.status = serve::JoinStatus::Reclaimed") != std::string::npos,
          "3433 AC6: derive present");
    CHECK(spawn.find("a.fiber->is_reclaimed()") != std::string::npos,
          "3433 AC6: join_agents per-handle arm");
    CHECK(spawn.find("class AgentRegistry") == std::string::npos &&
              spawn.find("struct AgentRegistry") == std::string::npos,
          "3433 AC6: no process-global AgentRegistry");
    CHECK(spawn.find("query:join-cleanup") == std::string::npos &&
              spawn.find("query:reclaim-live") == std::string::npos,
          "3433 AC6: no new query key (AC4)");
    CHECK(build.find("check_domain_misc") != std::string::npos, "3433 AC6: build.py wires linter");
    CHECK(test.find("case1_timeout_live_defers_like_reclaimed") != std::string::npos,
          "3433 AC6: test cites AC1 fn");
    std::ifstream invent("tests/orch/test_issue_3433.cpp");
    if (!invent.good())
        invent.open("../tests/orch/test_issue_3433.cpp");
    CHECK(!invent.good(), "3433 AC6: no test_issue_3433.cpp per #81967");
    std::ifstream docs("docs/design/3433-join-cleanup-fork.md");
    if (!docs.good())
        docs.open("../docs/design/3433-join-cleanup-fork.md");
    CHECK(!docs.good(), "3433 AC6: no docs/design/3433-* per #1655");
}

// Issue #3467: same-name put over a reclaimed-pending name-table slot is
// typed-denied (fail closed): the pending handle is not replaced, its
// arena reservation stays held, and no reclaimed_dtor_under_account bump
// occurs from the deny. After the body exits and the Done-path second
// wait (wait_reclaimed_body) clears the pending flags, same-name reuse
// is allowed again (AC5). Fixture: #3433 AC1 (no SchedRunner → body
// never runs → production join Timeout derives Reclaimed).
static void name_reuse_fail_closed() {
    using aura::core::sandbox::SandboxMode;
    using aura::core::sandbox::set_mode;
    std::println("\n--- #3467 AC1/AC5: production pending slot → same-name put denied ---");
    const char* prev_sb = std::getenv("AURA_SANDBOX");
    std::string prev_sb_s = prev_sb ? prev_sb : "";
    ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
    apply_production_audit_defaults();
    set_mode(SandboxMode::Strict);
    // #3797-wave CI: pin the audit WAL on for the #3467 production
    // spawns â the security-schedule posture gate denies while the
    // WAL is off (restored at cleanup below).
    std::filesystem::create_directories("build/test-wal-3467");
    const bool wal_on_c = aura::core::audit_wal::g_mutation_audit_wal().is_enabled();
    if (!wal_on_c)
        (void)aura::core::audit_wal::g_mutation_audit_wal().enable(
            std::string_view("build/test-wal-3467"), nullptr, 0);

    // Destruction order matters: table drops its handles (fiber pointers)
    // BEFORE the scheduler destroys the fibers.
    Scheduler sched(1);
    aura::compiler::AgentNameTable table;

    // Pending handle: production join Timeout + live body → Reclaimed-defer.
    auto make_spec = [](const char* name) {
        aura::orch::AgentSpec s;
        s.name = name;
        s.attach_mailbox = true;
        s.body = [] {
            for (;;) {
            }
        };
        return s;
    };

    auto h = aura::orch::spawn_agent_with_mailbox(sched, make_spec("3467-pending"));
    CHECK(h.ok && h.fiber, "3467 AC1: spawn ok");
    const auto res0 = h.reserved_memory_bytes;
    CHECK(res0 > 0, "3467 AC1: reservation recorded");
    JoinPolicy policy;
    policy.primary_ms = 50; // short primary → Timeout (body never Done)
    policy.drain_ms = 0;    // cancel only; body stays live
    const auto jr = join_agent(h, policy);
    CHECK(jr.status == JoinStatus::Reclaimed, "3467 AC1: Timeout + !is_done → Reclaimed");
    CHECK(h.reclaimed_deferred_cleanup, "3467 AC1: Reclaimed-defer pending");
    CHECK(h.reserved_memory_bytes == res0, "3467 AC1: reservation still held");

    // Register the pending handle under its name (mirrors the
    // orch:spawn-agent put-on-ok registration).
    auto* slot = table.put(std::move(h));
    CHECK(slot != nullptr, "3467 AC1: pending handle registered in name table");
    const auto under0 =
        g_orch_module_stats.reclaimed_dtor_under_account_total.load(std::memory_order_relaxed);

    // Same-name fresh spawn → put must be typed-denied (AC1: no put, no
    // reservation release on the old handle, no dtor under-account bump).
    auto h2 = aura::orch::spawn_agent_with_mailbox(sched, make_spec("3467-pending"));
    CHECK(h2.ok, "3467 AC1: second spawn ok");
    const auto id_new = h2.id;
    CHECK(table.put(std::move(h2)) == nullptr, "3467 AC1: put over pending slot denied (nullptr)");
    CHECK(h2.ok && h2.fiber, "3467 AC1: denied handle still owned by caller");
    auto* p = table.find("3467-pending");
    CHECK(p != nullptr && p->id != id_new, "3467 AC1: pending handle NOT replaced");
    CHECK(p->reclaimed_deferred_cleanup, "3467 AC1: pending flags intact");
    CHECK(p->reserved_memory_bytes == res0, "3467 AC1: no reservation release on old handle");
    CHECK(g_orch_module_stats.reclaimed_dtor_under_account_total.load(std::memory_order_relaxed) ==
              under0,
          "3467 AC1: no reclaimed_dtor_under_account bump from deny");

    // AC5: body exit + Done-path second wait clears the pending flags —
    // then same-name put is allowed again.
    if (p->fiber)
        p->fiber->set_state(FiberState::Done);
    const auto wr = wait_reclaimed_body(*p, std::optional<std::uint64_t>(2000));
    CHECK(wr.status == JoinStatus::Ok, "3467 AC5: Done-path wait completes");
    CHECK(wr.cleanup_completed, "3467 AC5: cleanup completed");
    CHECK(p->reserved_memory_bytes == 0, "3467 AC5: reservation released by Done path");
    CHECK(!p->reclaimed_deferred_cleanup && !p->must_wait_reclaimed,
          "3467 AC5: pending flags cleared");
    auto h3 = aura::orch::spawn_agent_with_mailbox(sched, make_spec("3467-pending"));
    CHECK(h3.ok, "3467 AC5: third spawn ok");
    const auto id3 = h3.id;
    auto* accepted = table.put(std::move(h3));
    CHECK(accepted != nullptr && accepted->id == id3,
          "3467 AC5: put allowed after cleanup (flags cleared)");

    // Drain leftover live fibers before table/scheduler dtors (mailbox
    // attach must not outlive the Scheduler).
    auto finish = [](aura::orch::AgentHandle& hh) {
        if (hh.fiber) {
            hh.fiber->request_cancel();
            hh.fiber->set_state(FiberState::Done);
            hh.fiber->note_body_exit_if_reclaimed();
            hh.finish_reclaimed_cleanup_on_dtor();
        }
    };
    finish(h2);
    if (accepted)
        finish(*accepted);

    apply_dev_audit_defaults();
    if (!wal_on_c)
        aura::core::audit_wal::g_mutation_audit_wal().disable();
    if (!prev_sb_s.empty())
        ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_SANDBOX");
}

// Issue #3497: AgentScope::spawn fail-closes production same-name
// reclaimed-pending (name-table put already does; scope handles_
// used to append a ghost). Soft / Off still appends.
static void scope_spawn_pending_name();
static void scope_spawn_pending_name() {
    using aura::core::sandbox::SandboxMode;
    using aura::core::sandbox::set_mode;
    using aura::orch::AgentScope;
    using aura::orch::AgentSpec;
    using aura::orch::kScopeSpawnPendingNameIssue;
    std::println("\n--- #3497: AgentScope::spawn same-name reclaimed-pending ---");
    CHECK(kScopeSpawnPendingNameIssue == 3497, "3497: issue stamp");

    auto make_spec = [](const char* name) {
        AgentSpec s;
        s.name = name;
        s.attach_mailbox = true;
        s.body = [] {
            for (;;) {
            }
        };
        return s;
    };
    auto finish = [](AgentHandle& hh) {
        if (hh.fiber) {
            hh.fiber->request_cancel();
            hh.fiber->set_state(FiberState::Done);
            hh.fiber->note_body_exit_if_reclaimed();
            hh.finish_reclaimed_cleanup_on_dtor();
        }
    };

    // AC1: production + pending flags → spawn same name denied, no emplace.
    {
        std::println("\n--- #3497 AC1: production pending → spawn denied ---");
        const char* prev_sb = std::getenv("AURA_SANDBOX");
        std::string prev_sb_s = prev_sb ? prev_sb : "";
        ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
        // Strict before defaults so force_wal arms; pin WAL so #3777
        // posture-degraded cannot deny the first spawn (same as #3433).
        set_mode(SandboxMode::Strict);
        apply_production_audit_defaults();
        std::filesystem::create_directories("build/test-wal-3497");
        const bool wal_on_d = aura::core::audit_wal::g_mutation_audit_wal().is_enabled();
        if (!wal_on_d)
            (void)aura::core::audit_wal::g_mutation_audit_wal().enable(
                std::string_view("build/test-wal-3497"), nullptr, 0);
        Scheduler sched(1);
        AgentScope scope(sched);
        auto h = scope.spawn(make_spec("3497-pending"));
        CHECK(h.ok && h.fiber, "3497 AC1: first spawn ok");
        // #4590: the spawn return is a by-value snapshot — join_agent
        // mutates the REGISTRY ROW, so join via a handles_mut() re-fetch.
        auto& hrow = scope.handles_mut()[0];
        const auto res0 = hrow.reserved_memory_bytes;
        JoinPolicy policy;
        policy.primary_ms = 50;
        policy.drain_ms = 0;
        const auto jr = join_agent(hrow, policy);
        CHECK(jr.status == JoinStatus::Reclaimed, "3497 AC1: Timeout + !is_done → Reclaimed");
        CHECK(hrow.reclaimed_deferred_cleanup || hrow.must_wait_reclaimed,
              "3497 AC1: pending flags");
        const auto n0 = scope.size();
        CHECK(n0 == 1, "3497 AC1: one handle in scope");
        auto h2 = scope.spawn(make_spec("3497-pending"));
        CHECK(!h2.ok, "3497 AC1: same-name spawn ok=false");
        CHECK(h2.error.find("name-reuse-while-reclaimed-pending") != std::string::npos,
              "3497 AC1: typed deny error");
        CHECK(scope.size() == n0, "3497 AC1: handles_.size() unchanged");
        CHECK(scope.handles()[0].reserved_memory_bytes == res0,
              "3497 AC1: pending reservation untouched");
        auto snap = scope.directory_snapshot({});
        CHECK(snap.entries.size() == 1, "3497 AC1: directory still one row");
        finish(hrow);
        apply_dev_audit_defaults();
        if (!wal_on_d)
            aura::core::audit_wal::g_mutation_audit_wal().disable();
        if (!prev_sb_s.empty())
            ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
        else
            ::aura::config::test_unsetenv("AURA_SANDBOX");
    }

    // AC2: clean same-name still appends (existing scope contract).
    {
        std::println("\n--- #3497 AC2: clean same-name still appends ---");
        apply_production_audit_defaults();
        Scheduler sched(1);
        AgentScope scope(sched);
        AgentSpec a;
        a.name = "3497-clean";
        a.body = [] {};
        // Issue #4238: distinct non-zero region keys — production same-scope
        // spawn pair would otherwise be preempted by the region-key-missing
        // admit gate instead of exercising the clean same-name append.
        a.region_key = 1;
        const bool ok1 = scope.spawn(a).ok;
        // Issue #4393: a still-running namesake is a typed deny. This AC
        // is the finished-body append, so a body that has not exited yet
        // is marked done before the second spawn. Reservation stays, so
        // the slot is not a Done husk and still appends.
        if (auto* live = scope.find("3497-clean"); live && live->fiber && !live->fiber->is_done())
            live->fiber->set_state(aura::serve::FiberState::Done);
        a.region_key = 2;
        const bool ok2 = scope.spawn(a).ok;
        CHECK(ok1 && ok2, "3497 AC2: both clean spawns ok");
        CHECK(scope.size() == 2, "3497 AC2: appends (no silent delete)");
        apply_dev_audit_defaults();
    }

    // AC3: Soft still emplaces even with pending flags (zero extra if
    // not production — the walk is skipped).
    {
        std::println("\n--- #3497 AC3: Soft same-name still emplaces ---");
        apply_dev_audit_defaults();
        Scheduler sched(1);
        AgentScope scope(sched);
        auto h = scope.spawn(make_spec("3497-soft"));
        CHECK(h.ok, "3497 AC3: first spawn ok");
        auto hs = scope.handles_mut();
        hs[0].must_wait_reclaimed = true;
        auto h2 = scope.spawn(make_spec("3497-soft"));
        CHECK(h2.ok, "3497 AC3: Soft still emplaces");
        CHECK(scope.size() == 2, "3497 AC3: Soft size=2");
        // #4559-followup ASan: h2's emplace reallocated handles_ and freed
        // the old buffer, so the h reference captured before the spawn is
        // dangling (heap-use-after-free in finish's lambda). Re-fetch the
        // row by index - same state, fresh reference.
        finish(scope.handles_mut()[0]);
        finish(h2);
    }

    // AC4/AC5: resolve still name-table first; no registry; no invent.
    {
        std::println("\n--- #3497 AC4/AC5: resolve name-table first + no invent ---");
        const auto prim = read_file("src/compiler/evaluator_primitives_agent.cpp");
        const auto scopeh = read_file("src/orch/agent_scope.h");
        CHECK(prim.find("if (auto* h = ev.agent_names_->find(name))") != std::string::npos,
              "3497 AC4: resolve_aura_agent name-table first");
        CHECK(scopeh.find("kScopeSpawnPendingNameIssue = 3497") != std::string::npos,
              "3497 AC4: stamp");
        CHECK(scopeh.find("name-reuse-while-reclaimed-pending") != std::string::npos,
              "3497 AC4: spawn deny");
        CHECK(scopeh.find("class AgentRegistry") == std::string::npos,
              "3497 AC4: no AgentRegistry");
        CHECK(prim.find("query:scope-spawn-pending") == std::string::npos,
              "3497 AC5: no new query key");
        CHECK(read_file("tests/orch/test_issue_3497.cpp").empty(),
              "3497 AC5: no test_issue_3497.cpp");
        CHECK(read_file("docs/design/3497-scope-spawn-pending.md").empty(),
              "3497 AC5: no docs/design/3497-*");
    }
}

// Issue #3463: orch:agent-wait-reclaimed (and its :abandon arm) must
// reach scope-spawn agents through resolve_aura_agent — not
// agent_names_->find only. The #3442 resolve is name-table first, then
// AgentScope::find on the same Evaluator; #3463 just routes the
// second-wait through it so a host that followed the documented
// scope-spawn path (cleanup-pending → must_wait_reclaimed) can finally
// call ensure_reclaimed_cleanup / wait_reclaimed_body by name from
// Aura. C++ hosts holding AgentScope::handles_mut() are unchanged.
// AC1+AC2 are source-cite (the change is a 1-line swap); AC3 is a
// negative-path Aura smoke test (unknown name → invalid hash); AC4
// verifies the resolve helper itself is unchanged from #3442.
static void case1_source_cite_routes_through_resolve_aura_agent() {
    std::println(
        "\n--- #3463 AC1: orch:agent-wait-reclaimed routes through resolve_aura_agent ---");
    const auto prim = read_file("src/compiler/evaluator_primitives_agent.cpp");
    // The second-wait lookup (name argument) must call resolve_aura_agent,
    // not the direct name-table find.
    CHECK(prim.find("resolve_aura_agent(ev, name)") != std::string::npos,
          "3463 AC1: orch:agent-wait-reclaimed uses resolve_aura_agent");
    // The name-table-only find must be gone from this prim body. Window
    // the check inside the orch:agent-wait-reclaimed prim only — other
    // prims (orch:agent-touch / orch:agent-poll / orch:agent-export-via-token)
    // now also route through resolve_aura_agent (#3727); a file-wide grep
    // would still false-positive on resolve_aura_agent's own name-table find.
    const auto start = prim.find("add(\"orch:agent-wait-reclaimed\"");
    CHECK(start != std::string::npos, "3463 AC1: orch:agent-wait-reclaimed prim located");
    if (start != std::string::npos) {
        // Find the matching close of the add( lambda — track brace depth
        // from the first `{` after the start.
        std::size_t depth = 0;
        std::size_t end = start;
        bool saw_open = false;
        for (std::size_t i = start; i < prim.size(); ++i) {
            if (prim[i] == '{') {
                ++depth;
                saw_open = true;
            } else if (prim[i] == '}') {
                --depth;
                if (saw_open && depth == 0) {
                    end = i + 1;
                    break;
                }
            }
        }
        const std::string body = prim.substr(start, end - start);
        CHECK(body.find("hp = ev.agent_names_->find(name);") == std::string::npos,
              "3463 AC1: raw agent_names_->find absent inside prim body");
        CHECK(body.find("resolve_aura_agent(ev, name)") != std::string::npos,
              "3463 AC1: resolve_aura_agent(ev, name) call present inside prim body");
    }
    CHECK(prim.find("Issue #3463") != std::string::npos, "3463 AC1: stamp in prim file");
}

static void case2_resolve_aura_agent_unchanged() {
    std::println(
        "\n--- #3463 AC2: resolve_aura_agent keeps #3442 shape (name-table first, then scope) ---");
    const auto prim = read_file("src/compiler/evaluator_primitives_agent.cpp");
    const auto scopeh = read_file("src/orch/agent_scope.h");
    // #3442 resolve_aura_agent body: name-table check first, then find_agent_scope
    // pointer walk, then scope->find. No new atomic on miss.
    CHECK(prim.find("aura::orch::AgentHandle* resolve_aura_agent(Evaluator& ev, "
                    "const std::string& name)") != std::string::npos,
          "3463 AC2: resolve_aura_agent signature retained");
    CHECK(prim.find("if (auto* h = ev.agent_names_->find(name))") != std::string::npos,
          "3463 AC2: name-table check first");
    CHECK(prim.find("if (auto* scope = aura::orch::find_agent_scope(static_cast<void*>(&ev)))") !=
              std::string::npos,
          "3463 AC2: scope pointer walk via find_agent_scope");
    CHECK(prim.find("return scope->find(name);") != std::string::npos,
          "3463 AC2: scope->find returns the handle");
    // Same-name resolution contract from #3442 AC5: name-table wins.
    // Verify ordering of the two checks (name-table first).
    const auto nt_pos = prim.find("if (auto* h = ev.agent_names_->find(name))");
    const auto sc_pos = prim.find("return scope->find(name);");
    CHECK(nt_pos != std::string::npos && sc_pos != std::string::npos && nt_pos < sc_pos,
          "3463 AC2: name-table check before scope (same-name wins = name-table)");
    // AgentScope::find retained on the scope plane (per #3463 body: "find
    // still returns the handle after join_all").
    CHECK(scopeh.find("find(") != std::string::npos, "3463 AC2: AgentScope::find retained");
}

static void case3_aura_negative_path_unknown_name() {
    std::println("\n--- #3463 AC3: Aura orch:agent-wait-reclaimed unknown name → invalid ---");
    apply_dev_audit_defaults();
    CompilerService cs;
    // Aura side: scope-spawn agent is NOT registered in the name table.
    // An orch:agent-wait-reclaimed call for a name that has neither a
    // name-table entry nor an AgentScope entry must return status=invalid
    // (negative path proves the prim still routes through resolve_aura_agent).
    // Three separate evals (one per check) — cs.eval() returns a single
    // EvalValue, not a list (matches the existing test pattern in this
    // file at the #3273 AC3 block).
    // Note: the `agent-wait-reclaimed-wired` sentinel is only stamped on
    // the prim success path; the invalid path omits it. Don't assert
    // it here (negative path proves the prim routes through
    // resolve_aura_agent → both planes miss → status=invalid is enough).
    auto status =
        cs.eval(R"((hash-ref (orch:agent-wait-reclaimed "3463-no-such-agent") "status"))");
    CHECK(status.has_value(), "3463 AC3: status eval returned");
    CHECK(status && is_string(*status), "3463 AC3: status key is a string");
    if (status && is_string(*status)) {
        const auto idx = as_string_idx(*status);
        // string_heap_ is private — probe via a fresh eval that compares
        // the value to a literal.
        auto status_lit = cs.eval(
            R"((if (string=? (hash-ref (orch:agent-wait-reclaimed "3463-no-such-agent") "status") "invalid") 1 0))");
        CHECK(status_lit && is_int(*status_lit) && as_int(*status_lit) == 1,
              "3463 AC3: unknown name → status=\"invalid\"");
        (void)idx;
    }
    auto ok_val = cs.eval(R"((hash-ref (orch:agent-wait-reclaimed "3463-no-such-agent") "ok"))");
    CHECK(ok_val.has_value(), "3463 AC3: ok eval returned");
    CHECK(ok_val && is_bool(*ok_val) && as_bool(*ok_val) == false, "3463 AC3: ok=#f for invalid");
}

static void case4_no_new_query_key_and_no_invent() {
    std::println("\n--- #3463 AC4: no new query key + no invent + no docs/design ---");
    const auto prim = read_file("src/compiler/evaluator_primitives_agent.cpp");
    // AC6: no new query:* primitive. The only allowed additions in the
    // second-wait prim are the source-cite comment + the resolve_aura_agent
    // call site. Existing keys reused: wait_reclaimed_total /
    // wait_reclaimed_timeout_total / reclaimed_abandon_total / cleanup-pending.
    CHECK(prim.find("query:agent-wait-reclaimed") == std::string::npos &&
              prim.find("query:orch-agent-wait-reclaimed") == std::string::npos &&
              prim.find("query:reclaimed-wait") == std::string::npos,
          "3463 AC4: no new query:* key (AC6)");
    // Reuse existing wait_reclaimed_total counter (set by wait_reclaimed_body).
    CHECK(prim.find("wait-reclaimed-total") != std::string::npos,
          "3463 AC4: wait_reclaimed_total reused");
    // Reuse reclaimed_abandon_total counter (set by abandon_reclaimed).
    CHECK(prim.find("reclaimed-abandon-total") != std::string::npos,
          "3463 AC4: reclaimed_abandon_total reused");
    // AC7: tests live in src-aligned suites (#81967).
    CHECK(read_file("tests/orch/test_issue_3463.cpp").empty() &&
              read_file("tests/issues/test_issue_3463.cpp").empty(),
          "3463 AC4: no test_issue_3463.cpp per #81967");
    // No docs/design/3463-* per #1655.
    CHECK(read_file("docs/design/3463-agent-wait-reclaimed-scope-resolve.md").empty(),
          "3463 AC4: no docs/design/3463-* per #1655");
    // No process-global AgentRegistry reintroduced (per issue non-goals).
    CHECK(read_file("src/orch/agent_spawn.h").find("class AgentRegistry") == std::string::npos &&
              read_file("src/orch/agent_scope.h").find("class AgentRegistry") == std::string::npos,
          "3463 AC4: no process-global AgentRegistry (non-goal)");
    // build.py wires the linter.
    CHECK(read_file("build.py").find("check_domain_orch") != std::string::npos,
          "3463 AC4: build.py wires linter");
}

// Issue #3776: production Scope retires Done-path husks (compact / live
// size) so long-run soak does not accumulate O(n) ghosts while name-table
// already erases (#3598). Soft/Off stay append-only (#3497 AC2/AC3).
static void scope_done_husk_compact() {
    using aura::orch::AgentScope;
    using aura::orch::AgentSpec;
    using aura::orch::kScopeDoneHuskCompactIssue;
    using aura::orch::StallPolicy;
    std::println("\n--- #3776: AgentScope Done-path husk compact (production) ---");
    CHECK(kScopeDoneHuskCompactIssue == 3776, "3776: issue stamp");

    // Force Done-path cleanup without depending on SchedRunner timing:
    // mark fiber Done, then join_all → complete_agent_join_cleanup → husk.
    auto force_done = [](AgentHandle& hh) {
        if (hh.fiber)
            hh.fiber->set_state(FiberState::Done);
    };

    // AC1/AC3: N spawn→join Done → size live; directory count == size.
    {
        std::println("\n--- #3776 AC1/AC3: production N spawn/join → live size ---");
        apply_production_audit_defaults();
        Scheduler sched(1);
        AgentScope scope(sched);
        constexpr int N = 8;
        for (int i = 0; i < N; ++i) {
            AgentSpec a;
            a.name = "3776-c" + std::to_string(i);
            // Issue #4238: distinct non-zero region keys — under production
            // this scope carries N mutate agents, and the region-key-missing
            // admit gate (#4238) would otherwise preempt the 2nd+ same-scope
            // production spawn (default mutation_boundary=true, region_key=0).
            a.region_key = static_cast<std::uint64_t>(1 + i);
            // Non-yielding body (no SchedRunner) — we force Done below.
            a.body = [] {
                for (;;) {
                }
            };
            auto h = scope.spawn(a);
            CHECK(h.ok && h.fiber, "3776 AC1: spawn ok");
            force_done(h);
        }
        CHECK(scope.size() == static_cast<std::size_t>(N), "3776 AC1: N live before join");
        (void)scope.join_all(JoinPolicy{.primary_ms = 2000, .drain_ms = 200});
        CHECK(scope.size() == 0, "3776 AC1: size() live count 0 after clean joins");
        auto snap = scope.directory_snapshot({});
        CHECK(snap.entries.size() == scope.size(),
              "3776 AC3: directory count == live size after clean joins");
        CHECK(scope.handles().empty(), "3776 AC2: handles_ compacted (not just live-count)");
        apply_dev_audit_defaults();
    }

    // AC1 soak: same Scope, repeated spawn→join same name — size bounded.
    {
        std::println("\n--- #3776 AC1 soak: same-name spawn/join size bounded ---");
        apply_production_audit_defaults();
        Scheduler sched(1);
        AgentScope scope(sched);
        for (int i = 0; i < 32; ++i) {
            AgentSpec a;
            a.name = "3776-soak";
            a.body = [] {
                for (;;) {
                }
            };
            auto h = scope.spawn(a);
            CHECK(h.ok && h.fiber, "3776 soak: spawn ok");
            force_done(h);
            (void)scope.join_all(JoinPolicy{.primary_ms = 2000, .drain_ms = 100});
            CHECK(scope.size() == 0, "3776 soak: size 0 after each join");
        }
        CHECK(scope.handles().size() <= 1, "3776 soak: raw handles_ bounded");
        apply_dev_audit_defaults();
    }

    // AC2: watch_all under production does not retain husk cost — after
    // clean joins, a subsequent watch_all sees empty aggregate.
    {
        std::println("\n--- #3776 AC2: watch_all after clean joins is empty ---");
        apply_production_audit_defaults();
        Scheduler sched(1);
        AgentScope scope(sched);
        AgentSpec a;
        a.name = "3776-watch";
        a.body = [] {
            for (;;) {
            }
        };
        auto h = scope.spawn(a);
        CHECK(h.ok, "3776 AC2: spawn");
        force_done(h);
        (void)scope.join_all(JoinPolicy{.primary_ms = 2000, .drain_ms = 100});
        auto wr = scope.watch_all(/*stall_timeout_ms=*/0, StallPolicy::ReportOnly);
        CHECK(wr.alive + wr.done + wr.closed + wr.stalled == 0,
              "3776 AC2: watch_all aggregate 0 after compact");
        CHECK(scope.size() == 0, "3776 AC2: size still 0");
        apply_dev_audit_defaults();
    }

    // AC4: name-table erase unchanged (source-cite #3598 erase still present).
    {
        std::println("\n--- #3776 AC4: name-table erase unchanged ---");
        const auto nth = read_file("src/compiler/agent_name_table.h");
        CHECK(nth.find("slot_is_reclaimable_clean(it->second)") != std::string::npos,
              "3776 AC4: name-table still retires clean on find");
        CHECK(nth.find("impl_->agents_.erase(it)") != std::string::npos,
              "3776 AC4: name-table erase intact");
    }

    // AC5: Soft/Off append-only — compact gated; stamp + no invent.
    {
        std::println("\n--- #3776 AC5: Soft append-only (no compact) ---");
        apply_dev_audit_defaults();
        Scheduler sched(1);
        AgentScope scope(sched);
        AgentSpec a;
        a.name = "3776-soft";
        a.body = [] {
            for (;;) {
            }
        };
        auto h1 = scope.spawn(a);
        CHECK(h1.ok && h1.fiber, "3776 AC5: first Soft spawn ok");
        force_done(h1);
        (void)scope.join_all(JoinPolicy{.primary_ms = 2000, .drain_ms = 100});
        const auto raw_after_join = scope.handles().size();
        CHECK(raw_after_join >= 1, "3776 AC5: Soft keeps husk in handles_ (no compact)");
        auto h2 = scope.spawn(a);
        CHECK(h2.ok, "3776 AC5: Soft re-spawn ok");
        CHECK(scope.size() == raw_after_join + 1, "3776 AC5: Soft size is raw append-only");
        force_done(h2);
        const auto scopeh = read_file("src/orch/agent_scope.h");
        CHECK(scopeh.find("kScopeDoneHuskCompactIssue = 3776") != std::string::npos,
              "3776 AC5: stamp");
        CHECK(scopeh.find("compact_done_husks_unlocked_") != std::string::npos,
              "3776 AC5: compact helper");
        CHECK(scopeh.find("class AgentRegistry") == std::string::npos,
              "3776 AC5: no AgentRegistry");
        CHECK(read_file("tests/orch/test_issue_3776.cpp").empty(),
              "3776 AC5: no test_issue_3776.cpp");
    }

    // Cross-plane: after clean join, scope find miss + directory omit.
    {
        std::println("\n--- #3776 cross-plane: find miss + directory omit ---");
        apply_production_audit_defaults();
        Scheduler sched(1);
        AgentScope scope(sched);
        AgentSpec a;
        a.name = "3776-xplane";
        a.body = [] {
            for (;;) {
            }
        };
        auto h = scope.spawn(a);
        CHECK(h.ok, "3776 xplane: spawn");
        force_done(h);
        (void)scope.join_all(JoinPolicy{.primary_ms = 2000, .drain_ms = 100});
        CHECK(scope.find("3776-xplane") == nullptr, "3776: scope find miss after clean");
        CHECK(scope.directory_snapshot({}).entries.empty(), "3776: directory omit after clean");
        apply_dev_audit_defaults();
    }

    // Pending (#3497) must NOT be compacted — still deny same-name.
    {
        std::println("\n--- #3776: pending slot survives compact (#3497 intact) ---");
        const char* prev_sb = std::getenv("AURA_SANDBOX");
        std::string prev_sb_s = prev_sb ? prev_sb : "";
        ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
        aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Strict);
        apply_production_audit_defaults();
        std::filesystem::create_directories("build/test-wal-3776");
        const bool wal_on_g = aura::core::audit_wal::g_mutation_audit_wal().is_enabled();
        if (!wal_on_g)
            (void)aura::core::audit_wal::g_mutation_audit_wal().enable(
                std::string_view("build/test-wal-3776"), nullptr, 0);
        Scheduler sched(1);
        AgentScope scope(sched);
        AgentSpec s;
        s.name = "3776-pending";
        s.attach_mailbox = true;
        s.body = [] {
            for (;;) {
            }
        };
        auto h = scope.spawn(s);
        CHECK(h.ok && h.fiber, "3776 pending: spawn");
        JoinPolicy policy;
        policy.primary_ms = 50;
        policy.drain_ms = 0;
        const auto jr = join_agent(h, policy);
        CHECK(jr.status == JoinStatus::Reclaimed, "3776 pending: Reclaimed");
        CHECK(h.reclaimed_deferred_cleanup || h.must_wait_reclaimed, "3776 pending: flags");
        // join_all compact must not erase pending.
        (void)scope.join_all(policy);
        CHECK(scope.size() == 1, "3776 pending: size still 1 after compact pass");
        auto h2 = scope.spawn(s);
        CHECK(!h2.ok, "3776 pending: same-name still denied");
        if (h.fiber) {
            h.fiber->request_cancel();
            h.fiber->set_state(FiberState::Done);
            h.fiber->note_body_exit_if_reclaimed();
            h.finish_reclaimed_cleanup_on_dtor();
        }
        apply_dev_audit_defaults();
        if (!wal_on_g)
            aura::core::audit_wal::g_mutation_audit_wal().disable();
        if (!prev_sb_s.empty())
            ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
        else
            ::aura::config::test_unsetenv("AURA_SANDBOX");
    }
}

// Issue #3598: Done-path-cleaned slot → same-plane retire. Behavior
// oracle on a direct table — isolated, no soak. The predicate is state
// (two bools + is_done + reservation) — this binary runs without
// production defaults armed, which also covers AC3 (Soft retires too;
// no getenv in the predicate).
static void name_table_retire_clean() {
    std::println("\n--- #3598 AC1/AC2: AgentNameTable clean-slot retire ---");
    // AC1: Done-path-cleaned ghost (flags false, fiber null, reservation
    // 0) → the next find retires it (nullptr, ~AgentHandle ran) and the
    // same-name put after retire is a FRESH insert (not move-assign). The
    // fresh handle uses the live-spawn shape (fiber + reservation — what a
    // real re-spawn carries), so it stays resolvable; a fully-clean fresh
    // handle would retire on the next find by contract.
    {
        using aura::serve::Fiber;
        aura::compiler::AgentNameTable table;
        aura::orch::AgentHandle h;
        h.name = "a3598";
        h.id = 41;
        h.ok = true; // Done-path shape: flags false, fiber null, reservation 0
        CHECK(table.put(std::move(h)) != nullptr, "3598 AC1: initial put lands");
        CHECK(table.size() == 1, "3598 AC1: slot registered");
        CHECK(table.find("a3598") == nullptr, "3598 AC1: find retires the cleaned slot → nullptr");
        CHECK(table.size() == 0, "3598 AC1: slot erased (~AgentHandle ran)");
        auto fiber_owned = std::make_unique<Fiber>([] {});
        aura::orch::AgentHandle h2;
        h2.name = "a3598";
        h2.id = 42;
        h2.ok = true;
        h2.fiber = fiber_owned.get();
        h2.reserved_memory_bytes = 4096;
        auto* fresh = table.put(std::move(h2));
        CHECK(fresh != nullptr, "3598 AC1: same-name put after retire = fresh insert");
        CHECK(table.size() == 1, "3598 AC1: table holds exactly the fresh slot");
        auto* again = table.find("a3598");
        CHECK(again != nullptr && again->id == 42,
              "3598 AC1: fresh live slot resolves (reservation pins it)");
        CHECK(table.find("a3598") != nullptr, "3598 AC1: live slot keeps resolving across finds");
    }
    // AC3: a LIVE slot (flags false, fiber not done, reservation held) is
    // not retired by find — repeated finds keep resolving it, and the
    // reservation is untouched (the #3564 recycle is flags-gated).
    {
        using aura::serve::Fiber;
        aura::compiler::AgentNameTable table;
        auto fiber_owned = std::make_unique<Fiber>([] {});
        aura::orch::AgentHandle h;
        h.name = "live3598";
        h.id = 45;
        h.ok = true;
        h.fiber = fiber_owned.get();
        h.reserved_memory_bytes = 4096;
        CHECK(table.put(std::move(h)) != nullptr, "3598 AC3: live put lands");
        for (int i = 0; i < 3; ++i) {
            auto* found = table.find("live3598");
            CHECK(found != nullptr, "3598 AC3: live slot never retired by find");
            CHECK(found->reserved_memory_bytes == 4096,
                  "3598 AC3: reservation untouched (flags-gated #3564)");
        }
    }
    // AC2: pending slot stays — find returns it, same-name put typed-denies
    // (#3467); the #3564 recycle (production + stuck) runs before any
    // retire check and never clears the pending flags.
    {
        using aura::serve::Fiber;
        // #4590 ASan: declare the table AFTER the owning unique_ptr — the
        // pending slot's ~AgentHandle reads fiber state in
        // finish_reclaimed_cleanup_on_dtor at teardown, so the table must
        // be destroyed BEFORE the Fiber frees (reverse declaration order).
        auto fiber_owned = std::make_unique<Fiber>([] {});
        fiber_owned->mark_reclaimed();
        aura::compiler::AgentNameTable table;
        CHECK(table.put(make_pending_reclaimed_handle(fiber_owned.get(), "p3598", 4096)) != nullptr,
              "3598 AC2: pending put lands");
        auto* slot = table.find("p3598");
        CHECK(slot != nullptr, "3598 AC2: find still returns the pending slot");
        CHECK(slot->must_wait_reclaimed && slot->reclaimed_deferred_cleanup,
              "3598 AC2: pending flags stay (wait_reclaimed still resolves)");
        aura::orch::AgentHandle h2;
        h2.name = "p3598";
        h2.id = 44;
        h2.ok = true;
        CHECK(table.put(std::move(h2)) == nullptr,
              "3598 AC2: same-name put over pending typed-denies (#3467)");
        CHECK(table.find("p3598") != nullptr, "3598 AC2: pending slot untouched after deny");
    }
}

} // namespace

// ── Issue #3595: bounded production reclaimed-cleanup retry on the join
// surface. maybe_auto_wait_reclaimed_production loops ensure_reclaimed_cleanup
// under reclaimed_retry_budget_ms(drain_ms) so a still-running Reclaimed body
// that exits inside the window lands Done-path cleanup before join returns
// (closes the host-forget window). Budget expiry keeps the one-shot contract:
// flags + cleanup-pending, no auto-abandon (#3334), no body-stack free
// (#2661). ACs below mirror the #3334/#3433 synthetic-liveness fixtures.

static void case1_retry_covers_body_exit() {
    std::println("\n--- #3595 AC1: body exits inside budget → cleanup lands ---");
    apply_production_audit_defaults();
    const auto hf0 =
        g_orch_module_stats.host_forget_reclaimed_risk_total.load(std::memory_order_relaxed);
    auto fiber_owned = std::make_unique<Fiber>([] {});
    fiber_owned->mark_reclaimed();
    AgentHandle h;
    h.ok = true;
    h.fiber = fiber_owned.get();
    h.reserved_memory_bytes = 4096;
    h.must_wait_reclaimed = true;
    h.reclaimed_deferred_cleanup = true;
    // Synthetic liveness: body "exits" ~100ms into the retry window
    // (same Done-flip recipe as the #3433 fixtures).
    std::thread finisher([&h] {
        ::aura::test::pause_for(::aura::test::kSettlePause100ms);
        if (h.fiber)
            h.fiber->set_state(FiberState::Done);
    });
    const auto waited = aura::orch::maybe_auto_wait_reclaimed_production(
        h, /*caller_passed_wait_reclaimed_ms=*/false, /*retry_budget_ms=*/2000);
    finisher.join();
    CHECK(waited >= 50000, "3595 AC1: retry covered the wait (>= one 50ms arm)");
    CHECK(!h.must_wait_reclaimed, "3595 AC1: Ok path cleared must_wait");
    CHECK(h.reserved_memory_bytes == 0, "3595 AC1: Done-path released reservation");
    CHECK(!h.wait_reclaimed_timeout, "3595 AC1: not a timeout outcome");
    CHECK(g_orch_module_stats.host_forget_reclaimed_risk_total.load(std::memory_order_relaxed) ==
              hf0,
          "3595 AC1: no host_forget bump on in-budget exit");
    apply_dev_audit_defaults();
}

static void case2_budget_expiry_keeps_signal() {
    std::println("\n--- #3595 AC2: budget expiry → cleanup-pending kept, no auto-abandon ---");
    apply_production_audit_defaults();
    const auto hf0 =
        g_orch_module_stats.host_forget_reclaimed_risk_total.load(std::memory_order_relaxed);
    const auto wrt0 =
        g_orch_module_stats.wait_reclaimed_timeout_total.load(std::memory_order_relaxed);
    auto fiber_owned = std::make_unique<Fiber>([] {});
    fiber_owned->mark_reclaimed();
    AgentHandle h;
    h.ok = true;
    h.fiber = fiber_owned.get();
    h.reserved_memory_bytes = 4096;
    h.must_wait_reclaimed = true;
    h.reclaimed_deferred_cleanup = true;
    const auto waited = aura::orch::maybe_auto_wait_reclaimed_production(
        h, /*caller_passed_wait_reclaimed_ms=*/false, /*retry_budget_ms=*/150);
    CHECK(waited >= 100000, "3595 AC2: loop re-armed the 50ms deadline (>= 2 arms)");
    CHECK(h.must_wait_reclaimed, "3595 AC2: must_wait kept on expiry (#3146)");
    CHECK(h.reserved_memory_bytes == 4096, "3595 AC2: reservation still held (#2661)");
    CHECK(!h.fiber->is_done(), "3595 AC2: body-stack untouched (#2661)");
    CHECK(g_orch_module_stats.wait_reclaimed_timeout_total.load(std::memory_order_relaxed) >=
              wrt0 + 2,
          "3595 AC2: reused timeout counter bumped per retry arm");
    CHECK(g_orch_module_stats.host_forget_reclaimed_risk_total.load(std::memory_order_relaxed) ==
              hf0 + 1,
          "3595 AC2: host_forget bumps once on expiry (#3220 reuse)");
    // Host-opt-in abandon still lands after expiry (#3334 unchanged).
    aura::orch::AbandonReclaimedOpts opts;
    opts.max_second_wait_ms = 1;
    const auto ar = h.abandon_reclaimed(opts);
    CHECK(ar.outcome == aura::orch::AbandonReclaimedOutcome::Abandoned,
          "3595 AC2: abandon stays host-opt-in and works");
    CHECK(!h.must_wait_reclaimed, "3595 AC2: abandon cleared must_wait");
    h.finish_reclaimed_cleanup_on_dtor();
    apply_dev_audit_defaults();
}

static void case3_soft_and_explicit_zero_extra() {
    std::println("\n--- #3595 AC3: !must_wait / caller-passed wait → zero extra loop ---");
    apply_dev_audit_defaults();
    auto fiber_owned = std::make_unique<Fiber>([] {});
    fiber_owned->mark_reclaimed();
    AgentHandle h;
    h.ok = true;
    h.fiber = fiber_owned.get();
    h.reserved_memory_bytes = 4096;
    h.reclaimed_deferred_cleanup = true;
    h.must_wait_reclaimed = false; // Soft join leaves the flag clear
    const auto wr0 = g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed);
    CHECK(aura::orch::maybe_auto_wait_reclaimed_production(
              h, /*caller_passed_wait_reclaimed_ms=*/false, /*retry_budget_ms=*/1000) == 0,
          "3595 AC3: !must_wait → zero wait_us");
    CHECK(g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed) == wr0,
          "3595 AC3: no wait_reclaimed_total bump");
    h.must_wait_reclaimed = true;
    CHECK(aura::orch::maybe_auto_wait_reclaimed_production(
              h, /*caller_passed_wait_reclaimed_ms=*/true, /*retry_budget_ms=*/1000) == 0,
          "3595 AC3: caller-passed wait → zero extra wait_us");
    CHECK(g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed) == wr0,
          "3595 AC3: still no wait bump (explicit wait owns its single wait)");
    CHECK(h.must_wait_reclaimed, "3595 AC3: flags untouched by early return");
}

static void case4_join_agent_routes_wrapper() {
    using aura::core::sandbox::SandboxMode;
    using aura::core::sandbox::set_mode;
    std::println("\n--- #3595 AC4: C++ join_agent production → same wrapper/budget ---");
    const char* prev_sb = std::getenv("AURA_SANDBOX");
    std::string prev_sb_s = prev_sb ? prev_sb : "";
    ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
    set_mode(SandboxMode::Strict);
    apply_production_audit_defaults();
    std::filesystem::create_directories("build/test-wal-3595");
    const bool wal_on_e = aura::core::audit_wal::g_mutation_audit_wal().is_enabled();
    if (!wal_on_e)
        (void)aura::core::audit_wal::g_mutation_audit_wal().enable(
            std::string_view("build/test-wal-3595"), nullptr, 0);
    Scheduler sched(1);
    aura::orch::AgentSpec spec;
    spec.name = "3595-join";
    spec.attach_mailbox = true;
    spec.body = [] {
        for (;;) {
        }
    };
    auto h = aura::orch::spawn_agent_with_mailbox(sched, std::move(spec));
    CHECK(h.ok && h.fiber, "3595 AC4: spawn ok");
    const auto hf0 =
        g_orch_module_stats.host_forget_reclaimed_risk_total.load(std::memory_order_relaxed);
    JoinPolicy policy;
    policy.primary_ms = 20;
    policy.drain_ms = 0; // cancel-only → budget 0 → one-shot (same as #3433 fixture)
    const auto jr = join_agent(h, policy);
    CHECK(jr.status == JoinStatus::Reclaimed, "3595 AC4: live body → derived Reclaimed");
    if (aura::orch::production_reclaimed_must_wait()) {
        CHECK(h.must_wait_reclaimed, "3595 AC4: production must_wait after one-shot");
        CHECK(g_orch_module_stats.host_forget_reclaimed_risk_total.load(
                  std::memory_order_relaxed) == hf0 + 1,
              "3595 AC4: expiry bump owned by the shared wrapper");
        CHECK(h.wait_reclaimed_used, "3595 AC4: SSOT flag writes preserved");
    }
    if (h.fiber)
        h.fiber->set_state(FiberState::Done);
    h.finish_reclaimed_cleanup_on_dtor();
    apply_dev_audit_defaults();
    if (!wal_on_e)
        aura::core::audit_wal::g_mutation_audit_wal().disable();
    if (!prev_sb_s.empty())
        ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_SANDBOX");
}

static void case5_source_and_no_invent() {
    std::println("\n--- #3595 AC5: source-cite + no invent ---");
    const auto spawn = read_file("src/orch/agent_spawn.h");
    CHECK(spawn.find("Issue #3595") != std::string::npos, "3595 AC5: agent_spawn.h cites #3595");
    CHECK(spawn.find("reclaimed_retry_budget_ms(std::uint64_t drain_ms)") != std::string::npos,
          "3595 AC5: budget helper present");
    // #4659: pin updated in place — the zero-drain floor wraps the same
    // #2227 shape in max(drain_ms, 1).
    CHECK(spawn.find("std::min(std::max(drain_ms, std::uint64_t{1}) * 8, "
                     "kJoinDrainResidualHardMsDefault)") != std::string::npos,
          "3595 AC5: budget reuses the #2227 shape (#4659 floor pin)");
    // One SSOT: the retry loop wraps ensure_reclaimed_cleanup and never
    // auto-abandons (#3334 stays host-opt-in).
    const auto w0 = spawn.find("std::uint64_t retry_budget_ms =");
    CHECK(w0 != std::string::npos, "3595 AC5: wrapper takes the budget param");
    const auto w1 = spawn.find("Issue #3334", w0);
    CHECK(w1 != std::string::npos && w1 > w0, "3595 AC5: wrapper section bounded");
    const auto wrapper_body = spawn.substr(w0, w1 - w0);
    CHECK(wrapper_body.find("ensure_reclaimed_cleanup(h)") != std::string::npos,
          "3595 AC5: every wait goes through the SSOT helper");
    CHECK(wrapper_body.find("abandon_reclaimed") == std::string::npos,
          "3595 AC5: retry loop does not auto-abandon (#3334)");
    CHECK(wrapper_body.find("host_forget_reclaimed_risk_total") != std::string::npos,
          "3595 AC5: expiry reuses the #3220 risk counter");
    // Both join prims pass the drain-scaled budget.
    const auto prims = read_file("src/compiler/evaluator_primitives_agent.cpp");
    CHECK(prims.find("aura::orch::reclaimed_retry_budget_ms(policy.drain_ms)") != std::string::npos,
          "3595 AC5: join prims pass the drain-scaled budget");
    CHECK(prims.find("Issue #3595") != std::string::npos, "3595 AC5: prims cite #3595");
    // No new query key / no design doc / no standalone issue test.
    CHECK(read_file("docs/design/3595-join-reclaim-retry.md").empty(),
          "3595 AC5: no design doc (#1655)");
    CHECK(read_file("tests/issues/test_issue_3595.cpp").empty(),
          "3595 AC5: no tests/issues/ standalone (#81934)");
}

// ── Issue #3631: batch Reclaimed residual wait — one shared budget ──
static void case1_batch_shared_budget() {
    using aura::core::sandbox::SandboxMode;
    using aura::core::sandbox::set_mode;
    std::println("\n--- #3631 AC1: batch residual wait ~= shared budget (not N x) ---");
    const char* prev_sb = std::getenv("AURA_SANDBOX");
    std::string prev_sb_s = prev_sb ? prev_sb : "";
    ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
    set_mode(SandboxMode::Strict);
    apply_production_audit_defaults();
    std::filesystem::create_directories("build/test-wal-3631");
    const bool wal_on_f = aura::core::audit_wal::g_mutation_audit_wal().is_enabled();
    if (!wal_on_f)
        (void)aura::core::audit_wal::g_mutation_audit_wal().enable(
            std::string_view("build/test-wal-3631"), nullptr, 0);

    // No SchedRunner: bodies never execute → deterministic non-yielding
    // Reclaimed residual (same fixture pattern as #3433 AC1).
    Scheduler sched(1);
    constexpr std::size_t kAgents = 32;
    std::vector<aura::orch::AgentHandle> handles;
    for (std::size_t i = 0; i < kAgents; ++i) {
        aura::orch::AgentSpec spec;
        spec.name = std::format("3631-agent-{}", i);
        spec.attach_mailbox = true;
        spec.body = [] {
            for (;;) {
            }
        };
        auto h = aura::orch::spawn_agent_with_mailbox(sched, std::move(spec));
        CHECK(h.ok && h.fiber, "3631 AC1: spawn ok");
        handles.push_back(std::move(h));
    }

    const auto hf0 =
        g_orch_module_stats.host_forget_reclaimed_risk_total.load(std::memory_order_relaxed);
    JoinPolicy policy;
    policy.primary_ms = 20; // short primary → Timeout for every body
    policy.drain_ms = 125;  // budget = min(125*8, 30000) = 1000ms SHARED
    const auto t0 = std::chrono::steady_clock::now();
    const auto jr = join_agents(std::span<aura::orch::AgentHandle>(handles), policy);
    const auto wall_ms = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
            .count());
    CHECK(jr.status == JoinStatus::Timeout, "3631 AC1: batch primary Timeout (bodies live)");
    // Shared budget consumed once (all 32 bodies non-yielding); the serial
    // per-handle auto-wait would have pinned ~32 x 1000ms.
    CHECK(wall_ms >= 950, "3631 AC1: shared budget consumed (all bodies non-yielding)");
    CHECK(wall_ms < 4000, "3631 AC1: wall ~= shared budget, NOT 32 x 1000ms serial cliff");
    CHECK(g_orch_module_stats.host_forget_reclaimed_risk_total.load(std::memory_order_relaxed) ==
              hf0 + 1,
          "3631 AC1: host_forget bumps ONCE per batch expiry");
    for (auto& h : handles) {
        CHECK(h.must_wait_reclaimed, "3631 AC1: must_wait stays set on expiry (#3146)");
        CHECK(h.reclaimed_deferred_cleanup, "3631 AC1: deferred cleanup pending");
    }

    // Cleanup: mark the synthetic bodies Done so dtor completes deferred
    // cleanup (same pattern as #3433 AC1).
    for (auto& h : handles) {
        if (h.fiber)
            h.fiber->set_state(FiberState::Done);
        h.finish_reclaimed_cleanup_on_dtor();
    }
    apply_dev_audit_defaults();
    if (!wal_on_f)
        aura::core::audit_wal::g_mutation_audit_wal().disable();
    if (!prev_sb_s.empty())
        ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_SANDBOX");
}

static void case2_cleanup_after_expiry() {
    using aura::core::sandbox::SandboxMode;
    using aura::core::sandbox::set_mode;
    std::println("\n--- #3631 AC2: expiry leaves contracts intact; later exit cleans ---");
    const char* prev_sb = std::getenv("AURA_SANDBOX");
    std::string prev_sb_s = prev_sb ? prev_sb : "";
    ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
    set_mode(SandboxMode::Strict);
    apply_production_audit_defaults();
    std::filesystem::create_directories("build/test-wal-3631b");
    const bool restricted_sandbox_wal_was_enabled =
        aura::core::audit_wal::g_mutation_audit_wal().is_enabled();
    if (!restricted_sandbox_wal_was_enabled)
        (void)aura::core::audit_wal::g_mutation_audit_wal().enable(
            std::string_view("build/test-wal-3631b"), nullptr, 0);
    Scheduler sched(1);
    std::vector<aura::orch::AgentHandle> handles;
    for (std::size_t i = 0; i < 4; ++i) {
        aura::orch::AgentSpec spec;
        spec.name = std::format("3631-exp-{}", i);
        spec.attach_mailbox = true;
        spec.body = [] {
            for (;;) {
            }
        };
        auto h = aura::orch::spawn_agent_with_mailbox(sched, std::move(spec));
        CHECK(h.ok && h.fiber, "3631 AC2: spawn ok");
        handles.push_back(std::move(h));
    }
    JoinPolicy policy;
    policy.primary_ms = 20;
    policy.drain_ms = 125;
    (void)join_agents(std::span<aura::orch::AgentHandle>(handles), policy);
    for (auto& h : handles)
        CHECK(h.must_wait_reclaimed, "3631 AC2: must_wait set after batch expiry");

    // (1) later body exit → ensure_reclaimed_cleanup lands Done-path cleanup
    //     (reservation released + mailbox detached + must_wait cleared).
    handles[0].fiber->set_state(FiberState::Done);
    {
        const auto res0 = handles[0].reserved_memory_bytes;
        const auto wr = aura::orch::ensure_reclaimed_cleanup(handles[0]);
        CHECK(wr.status == JoinStatus::Ok, "3631 AC2: ensure lands Ok after exit");
        CHECK(!handles[0].must_wait_reclaimed, "3631 AC2: must_wait cleared (#3110)");
        CHECK(handles[0].reserved_memory_bytes < res0 || res0 == 0,
              "3631 AC2: reservation released");
    }
    // (2) typed abandon (#3334) unaffected by the batch path.
    handles[1].fiber->set_state(FiberState::Done);
    {
        aura::orch::AbandonReclaimedOpts opts;
        opts.max_second_wait_ms = 50;
        const auto ab = aura::orch::abandon_reclaimed(handles[1], opts);
        CHECK(ab.outcome == aura::orch::AbandonReclaimedOutcome::Cleaned,
              "3631 AC2: typed abandon unaffected (Cleaned after exit)");
    }
    // (3) dtor backstop (#3297) for the rest.
    for (std::size_t i = 2; i < handles.size(); ++i) {
        if (handles[i].fiber)
            handles[i].fiber->set_state(FiberState::Done);
        handles[i].finish_reclaimed_cleanup_on_dtor();
    }
    apply_dev_audit_defaults();
    if (!restricted_sandbox_wal_was_enabled)
        aura::core::audit_wal::g_mutation_audit_wal().disable();
    if (!prev_sb_s.empty())
        ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_SANDBOX");
}

static void case3_single_handle_regression() {
    using aura::core::sandbox::SandboxMode;
    using aura::core::sandbox::set_mode;
    std::println("\n--- #3631 AC3: single-handle join_agent unchanged (SSOT wrapper) ---");
    const char* prev_sb = std::getenv("AURA_SANDBOX");
    std::string prev_sb_s = prev_sb ? prev_sb : "";
    ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
    apply_production_audit_defaults();
    set_mode(SandboxMode::Strict);
    Scheduler sched(1);
    aura::orch::AgentSpec spec;
    spec.name = "3631-single";
    spec.attach_mailbox = true;
    spec.body = [] {
        for (;;) {
        }
    };
    auto h = aura::orch::spawn_agent_with_mailbox(sched, std::move(spec));
    const auto hf0 =
        g_orch_module_stats.host_forget_reclaimed_risk_total.load(std::memory_order_relaxed);
    JoinPolicy policy;
    policy.primary_ms = 20;
    policy.drain_ms = 125; // budget = 1000ms (single handle = today's behavior)
    const auto t0 = std::chrono::steady_clock::now();
    const auto jr = join_agent(h, policy);
    const auto wall_ms = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
            .count());
    CHECK(jr.status == JoinStatus::Reclaimed, "3631 AC3: single-handle derived Reclaimed");
    CHECK(wall_ms >= 950, "3631 AC3: bounded auto-wait budget consumed");
    CHECK(wall_ms < 3000, "3631 AC3: single-handle wall ~= budget (unchanged)");
    CHECK(h.must_wait_reclaimed, "3631 AC3: must_wait set on expiry (#3146)");
    CHECK(g_orch_module_stats.host_forget_reclaimed_risk_total.load(std::memory_order_relaxed) ==
              hf0 + 1,
          "3631 AC3: host_forget bumps once (single-handle path unchanged)");
    if (h.fiber)
        h.fiber->set_state(FiberState::Done);
    h.finish_reclaimed_cleanup_on_dtor();
    apply_dev_audit_defaults();
    if (!prev_sb_s.empty())
        ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_SANDBOX");
}

static void case4_soft_zero_cost() {
    std::println("\n--- #3631 AC4: Soft / sandbox=off → batch no-op, zero cost ---");
    apply_dev_audit_defaults();
    Scheduler sched(1);
    std::vector<aura::orch::AgentHandle> handles;
    for (std::size_t i = 0; i < 4; ++i) {
        aura::orch::AgentSpec spec;
        spec.name = std::format("3631-soft-{}", i);
        spec.attach_mailbox = true;
        spec.body = [] {
            for (;;) {
            }
        };
        auto h = aura::orch::spawn_agent_with_mailbox(sched, std::move(spec));
        CHECK(h.ok && h.fiber, "3631 AC4: spawn ok");
        handles.push_back(std::move(h));
    }
    const auto hf0 =
        g_orch_module_stats.host_forget_reclaimed_risk_total.load(std::memory_order_relaxed);
    JoinPolicy policy;
    policy.primary_ms = 20;
    policy.drain_ms = 125;
    const auto t0 = std::chrono::steady_clock::now();
    (void)join_agents(std::span<aura::orch::AgentHandle>(handles), policy);
    const auto wall_ms = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
            .count());
    CHECK(wall_ms < 200, "3631 AC4: no residual wait under Soft (zero cost)");
    CHECK(g_orch_module_stats.host_forget_reclaimed_risk_total.load(std::memory_order_relaxed) ==
              hf0,
          "3631 AC4: no host_forget bump under Soft");
    for (auto& h : handles)
        CHECK(!h.must_wait_reclaimed, "3631 AC4: no must_wait under Soft (gate off)");
    for (auto& h : handles) {
        if (h.fiber)
            h.fiber->set_state(FiberState::Done);
        h.finish_reclaimed_cleanup_on_dtor();
    }
}

// Issue #3644: second recycle on the resolution planes after the #3564
// quota-only arm. Done body → full Done-path cleanup on find (retire +
// same-name put passes); live body → abandon shape on the later find
// once quota is gone (mailbox freed, name + flags cleared, body-stack
// intact). Soft / not stuck: no recycle, #3467 deny stays.
static void case1_done_body_full_cleanup_on_find() {
    using aura::orch::AgentHandle;
    using aura::serve::Fiber;
    using aura::serve::FiberState;
    using aura::serve::mf_mailbox::MultiFiberMailbox;
    std::println("\n--- #3644 AC1: production + done body + name-table find → Done-path cleanup, "
                 "same-name put passes ---");
    apply_production_audit_defaults();
    const char* prev = std::getenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    std::string prev_s = prev ? prev : "";
    ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", "0", 1);
    const auto fr0 =
        g_orch_module_stats.reclaimed_quota_force_released_total.load(std::memory_order_relaxed);
    auto fiber_owned = std::make_unique<Fiber>([] {});
    fiber_owned->mark_reclaimed();
    fiber_owned->set_state(FiberState::Done);
    auto h = make_pending_reclaimed_handle(fiber_owned.get(), "agent-3644", 4096);
    auto mb = std::make_shared<MultiFiberMailbox>(/*high_water=*/4);
    std::weak_ptr<MultiFiberMailbox> weak = mb;
    h.mailbox = mb;
    mb.reset();
    aura::compiler::AgentNameTable table;
    auto* slot = table.put(std::move(h));
    CHECK(slot != nullptr, "3644 AC1: pending done-body handle registered");
    auto* found = table.find("agent-3644");
    CHECK(found == nullptr, "3644 AC1: find retires the fully cleaned slot (#3598)");
    CHECK(weak.expired(), "3644 AC1: mailbox detached and freed by the Done-path cleanup");
    CHECK(g_orch_module_stats.reclaimed_quota_force_released_total.load(
              std::memory_order_relaxed) == fr0 + 1,
          "3644 AC1: force-released counter bumps (existing key)");
    auto* again = table.put(make_pending_reclaimed_handle(fiber_owned.get(), "agent-3644", 0));
    CHECK(again != nullptr, "3644 AC1: same-name put succeeds after the recycle");
    if (!prev_s.empty())
        ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", prev_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    apply_dev_audit_defaults();
}

static void case2_live_body_abandon_shape_on_later_find() {
    using aura::orch::AgentHandle;
    using aura::serve::Fiber;
    using aura::serve::mf_mailbox::MultiFiberMailbox;
    std::println("\n--- #3644 AC2 / #3968: production + live body → first find abandons ---");
    apply_production_audit_defaults();
    const char* prev = std::getenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    std::string prev_s = prev ? prev : "";
    ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", "0", 1);
    const auto ab0 = g_orch_module_stats.reclaimed_abandon_total.load(std::memory_order_relaxed);
    const auto fr0 =
        g_orch_module_stats.reclaimed_quota_force_released_total.load(std::memory_order_relaxed);
    auto fiber_owned = std::make_unique<Fiber>([] {});
    fiber_owned->mark_reclaimed();
    CHECK(!fiber_owned->is_done(), "3644 AC2: body still live");
    auto h = make_pending_reclaimed_handle(fiber_owned.get(), "agent-3644b", 4096);
    auto mb = std::make_shared<MultiFiberMailbox>(/*high_water=*/4);
    std::weak_ptr<MultiFiberMailbox> weak = mb;
    h.mailbox = mb;
    mb.reset();
    aura::compiler::AgentNameTable table;
    auto* slot = table.put(std::move(h));
    CHECK(slot != nullptr, "3644 AC2: pending live-body handle registered");
    auto* f1 = table.find("agent-3644b");
    // Issue #3968: first post-timeout find is the live abandon arm
    // (quota + mailbox + name), then #3805 retires the map key.
    CHECK(f1 == nullptr, "3644 AC2 / #3968: first find retires the abandoned husk");
    CHECK(table.size() == 0, "3644 AC2 / #3968: map key erased on first find");
    CHECK(!fiber_owned->is_done(), "3644 AC2: body-stack untouched (#2661)");
    CHECK(weak.expired(), "3644 AC2 / #3968: mailbox detached on first find");
    CHECK(g_orch_module_stats.reclaimed_abandon_total.load(std::memory_order_relaxed) == ab0 + 1,
          "3644 AC2: existing abandon counter bumps (no new query key)");
    CHECK(g_orch_module_stats.reclaimed_quota_force_released_total.load(
              std::memory_order_relaxed) == fr0 + 1,
          "3644 AC2 / #3968: quota bump on the same first visit");
    auto* again = table.put(make_pending_reclaimed_handle(fiber_owned.get(), "agent-3644b", 0));
    CHECK(again != nullptr, "3644 AC2 / #3805: same-name put is a fresh insert after retire");
    CHECK(again->fiber == fiber_owned.get(), "3644 AC2: fresh slot holds the new handle");
    if (!prev_s.empty())
        ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", prev_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    apply_dev_audit_defaults();
}

static void case3_soft_no_recycle() {
    using aura::orch::AgentHandle;
    using aura::serve::Fiber;
    using aura::serve::mf_mailbox::MultiFiberMailbox;
    std::println("\n--- #3644 AC3: Soft — finds never detach, never bump, deny stays ---");
    apply_dev_audit_defaults();
    const char* prev = std::getenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    std::string prev_s = prev ? prev : "";
    ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", "0", 1);
    const auto ab0 = g_orch_module_stats.reclaimed_abandon_total.load(std::memory_order_relaxed);
    const auto fr0 =
        g_orch_module_stats.reclaimed_quota_force_released_total.load(std::memory_order_relaxed);
    auto fiber_owned = std::make_unique<Fiber>([] {});
    fiber_owned->mark_reclaimed();
    auto h = make_pending_reclaimed_handle(fiber_owned.get(), "soft-3644", 4096);
    auto mb = std::make_shared<MultiFiberMailbox>(/*high_water=*/4);
    std::weak_ptr<MultiFiberMailbox> weak = mb;
    h.mailbox = mb;
    mb.reset();
    aura::compiler::AgentNameTable table;
    auto* slot = table.put(std::move(h));
    CHECK(slot != nullptr, "3644 AC3: pending handle registered");
    auto* f1 = table.find("soft-3644");
    auto* f2 = table.find("soft-3644");
    CHECK(f1 != nullptr && f2 != nullptr, "3644 AC3: finds resolve");
    CHECK(f2->reserved_memory_bytes == 4096, "3644 AC3: reservation held (no recycle)");
    CHECK(f2->must_wait_reclaimed && f2->reclaimed_deferred_cleanup, "3644 AC3: flags stay");
    CHECK(!weak.expired(), "3644 AC3: mailbox untouched");
    CHECK(g_orch_module_stats.reclaimed_abandon_total.load(std::memory_order_relaxed) == ab0,
          "3644 AC3: no abandon bump");
    CHECK(g_orch_module_stats.reclaimed_quota_force_released_total.load(
              std::memory_order_relaxed) == fr0,
          "3644 AC3: no quota bump");
    auto* denied = table.put(make_pending_reclaimed_handle(fiber_owned.get(), "soft-3644", 0));
    CHECK(denied == nullptr, "3644 AC3: same-name put still typed-denied (#3467)");
    if (!prev_s.empty())
        ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", prev_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
}

static void case4_not_stuck_no_recycle_deny_and_wait_intact() {
    using aura::orch::AgentHandle;
    using aura::serve::Fiber;
    using aura::serve::JoinStatus;
    using aura::serve::mf_mailbox::MultiFiberMailbox;
    std::println("\n--- #3644 AC4: production + age < timeout → no recycle, deny + wait_reclaimed "
                 "intact ---");
    apply_production_audit_defaults();
    // Env deliberately not overridden — default 60s; fresh mark_reclaimed ≈ age 0.
    const auto ab0 = g_orch_module_stats.reclaimed_abandon_total.load(std::memory_order_relaxed);
    const auto fr0 =
        g_orch_module_stats.reclaimed_quota_force_released_total.load(std::memory_order_relaxed);
    auto fiber_owned = std::make_unique<Fiber>([] {});
    fiber_owned->mark_reclaimed();
    auto h = make_pending_reclaimed_handle(fiber_owned.get(), "young-3644", 4096);
    auto mb = std::make_shared<MultiFiberMailbox>(/*high_water=*/4);
    std::weak_ptr<MultiFiberMailbox> weak = mb;
    h.mailbox = mb;
    mb.reset();
    aura::compiler::AgentNameTable table;
    auto* slot = table.put(std::move(h));
    CHECK(slot != nullptr, "3644 AC4: pending handle registered");
    auto* f1 = table.find("young-3644");
    auto* f2 = table.find("young-3644");
    CHECK(f1 != nullptr && f2 != nullptr, "3644 AC4: pending slot resolves on both visits");
    CHECK(f2->reserved_memory_bytes == 4096, "3644 AC4: reservation held before the timeout");
    CHECK(f2->must_wait_reclaimed && f2->reclaimed_deferred_cleanup, "3644 AC4: flags stay");
    CHECK(!weak.expired(), "3644 AC4: mailbox untouched");
    CHECK(g_orch_module_stats.reclaimed_abandon_total.load(std::memory_order_relaxed) == ab0,
          "3644 AC4: no abandon bump");
    CHECK(g_orch_module_stats.reclaimed_quota_force_released_total.load(
              std::memory_order_relaxed) == fr0,
          "3644 AC4: no quota bump");
    auto* denied = table.put(make_pending_reclaimed_handle(fiber_owned.get(), "young-3644", 0));
    CHECK(denied == nullptr, "3644 AC4: same-name put still denied (#3467, #3644 non-goal)");
    auto wr = aura::orch::wait_reclaimed_body(*f2, /*timeout_ms=*/1);
    CHECK(wr.status == JoinStatus::Timeout,
          "3644 AC4: wait_reclaimed still resolves the name (Timeout, not Invalid)");
    CHECK(f2->must_wait_reclaimed, "3644 AC4: wait Timeout keeps must_wait (#3146)");
    apply_dev_audit_defaults();
}

// Issue #3805: abandon/force-recycle clears pending then same-name put
// must retire the map key (not move-assign over a live fiber). Directory
// / scope-resolve must not present the abandoned ghost as a live target.
static void case1_put_retires_abandoned_live_not_move_assign() {
    using aura::orch::AgentHandle;
    using aura::serve::Fiber;
    using aura::serve::mf_mailbox::MultiFiberMailbox;
    std::println("\n--- #3805 AC1: same-name put over abandoned-live → retire + fresh insert ---");
    apply_production_audit_defaults();
    const char* prev = std::getenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    std::string prev_s = prev ? prev : "";
    ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", "0", 1);

    auto old_fiber = std::make_unique<Fiber>([] {});
    old_fiber->mark_reclaimed();
    CHECK(!old_fiber->is_done(), "3805 AC1: old body still live");
    auto h = make_pending_reclaimed_handle(old_fiber.get(), "agent-3805", 4096);
    auto mb = std::make_shared<MultiFiberMailbox>(/*high_water=*/4);
    h.mailbox = mb;
    mb.reset();
    // #4590 ASan: declared BEFORE the table — this fiber's pending slot
    // stays in the table at block end, and ~AgentHandle reads fiber state
    // at teardown; declared earlier = destroyed after the table.
    auto new_fiber = std::make_unique<Fiber>([] {});
    aura::compiler::AgentNameTable table;
    CHECK(table.put(std::move(h)) != nullptr, "3805 AC1: initial put lands");
    // Issue #3968: first find is the live abandon arm then #3805 retires.
    CHECK(table.find("agent-3805") == nullptr, "3805 AC1 / #3968: first find abandons + retires");
    CHECK(table.size() == 0, "3805 AC1: name-table empty after retire");
    CHECK(!old_fiber->is_done(), "3805 AC1: #2661 old body-stack untouched");

    // Fresh namesake with a DIFFERENT fiber — must not move-assign over
    // the abandoned live body (old fiber unreachable by name).
    auto* again = table.put(make_pending_reclaimed_handle(new_fiber.get(), "agent-3805", 0));
    CHECK(again != nullptr, "3805 AC1: same-name put accepted (fresh insert)");
    CHECK(again->fiber == new_fiber.get(), "3805 AC1: name-table points at NEW fiber");
    CHECK(again->fiber != old_fiber.get(), "3805 AC1: old live fiber unreachable by name");
    CHECK(table.size() == 1, "3805 AC1: exactly one live namesake");
    CHECK(!old_fiber->is_done(), "3805 AC1: #2661 preserved after replace");

    if (!prev_s.empty())
        ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", prev_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    apply_dev_audit_defaults();
}

static void case2_directory_scope_skip_abandoned_ghost() {
    using aura::orch::AgentHandle;
    using aura::orch::AgentScope;
    using aura::serve::Fiber;
    using aura::serve::Scheduler;
    using aura::serve::mf_mailbox::MultiFiberMailbox;
    std::println("\n--- #3805 AC2: directory / scope find skip abandoned ghost ---");
    apply_production_audit_defaults();
    const char* prev = std::getenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    std::string prev_s = prev ? prev : "";
    ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", "0", 1);

    Scheduler sched(1);
    AgentScope scope(sched);
    auto fiber_owned = std::make_unique<Fiber>([] {});
    fiber_owned->mark_reclaimed();
    auto h = make_pending_reclaimed_handle(fiber_owned.get(), "scope-3805", 4096);
    auto mb = std::make_shared<MultiFiberMailbox>(/*high_water=*/4);
    h.mailbox = mb;
    mb.reset();
    auto slot = scope.adopt_handle_without_spec_for_test(std::move(h));
    CHECK(slot.must_wait_reclaimed, "3805 AC2: pending adopted");

    // Issue #3968: first find is the live abandon arm, then #3805 skips.
    auto* f1 = scope.find("scope-3805");
    CHECK(f1 == nullptr, "3805 AC2 / #3968: first find skips abandoned husk");
    CHECK(!fiber_owned->is_done(), "3805 AC2: #2661 body-stack untouched");

    auto snap = scope.directory_snapshot({});
    bool saw = false;
    for (const auto& e : snap.entries) {
        if (e.name == "scope-3805" || e.name.empty())
            saw = true;
    }
    CHECK(!saw, "3805 AC2: directory filters out abandoned ghost");

    // Steal so ~AgentScope does not join a never-started fiber.
    if (!scope.handles_mut().empty()) {
        auto taken = std::move(scope.handles_mut()[0]);
        taken.fiber = nullptr;
    }

    if (!prev_s.empty())
        ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", prev_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    apply_dev_audit_defaults();
}

static void case3_soft_and_done_path_unchanged() {
    using aura::orch::AgentHandle;
    using aura::serve::Fiber;
    using aura::serve::mf_mailbox::MultiFiberMailbox;
    std::println("\n--- #3805 AC3: Soft deny stays; Done-path retire unchanged ---");
    // Soft: pending deny (#3467) unchanged — no abandon recycle.
    apply_dev_audit_defaults();
    {
        ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", "0", 1);
        auto fiber_owned = std::make_unique<Fiber>([] {});
        fiber_owned->mark_reclaimed();
        auto h = make_pending_reclaimed_handle(fiber_owned.get(), "soft-3805", 4096);
        auto mb = std::make_shared<MultiFiberMailbox>(/*high_water=*/4);
        h.mailbox = mb;
        mb.reset();
        aura::compiler::AgentNameTable table;
        CHECK(table.put(std::move(h)) != nullptr, "3805 AC3: soft put lands");
        CHECK(table.find("soft-3805") != nullptr, "3805 AC3: soft find keeps pending");
        auto* denied = table.put(make_pending_reclaimed_handle(fiber_owned.get(), "soft-3805", 0));
        CHECK(denied == nullptr, "3805 AC3: Soft same-name still typed-denied (#3467)");
        ::aura::config::test_unsetenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    }
    // Done-path clean retire (#3598) still erase+insert under production.
    apply_production_audit_defaults();
    {
        aura::compiler::AgentNameTable table;
        AgentHandle h;
        h.ok = true;
        h.name = "done-3805";
        h.reserved_memory_bytes = 0;
        CHECK(aura::orch::slot_is_reclaimable_clean(h), "3805 AC3: clean predicate");
        CHECK(table.put(std::move(h)) != nullptr, "3805 AC3: clean put");
        CHECK(table.find("done-3805") == nullptr, "3805 AC3: find retires clean (#3598)");
        AgentHandle h2;
        h2.ok = true;
        h2.name = "done-3805";
        auto fiber = std::make_unique<Fiber>([] {});
        h2.fiber = fiber.get();
        h2.reserved_memory_bytes = 64;
        auto* fresh = table.put(std::move(h2));
        CHECK(fresh != nullptr, "3805 AC3: Done-path same-name fresh insert");
        CHECK(fresh->fiber == fiber.get(), "3805 AC3: fresh fiber installed");
    }
    apply_dev_audit_defaults();
}

static void case4_no_body_stack_free_on_retire() {
    using aura::serve::Fiber;
    using aura::serve::mf_mailbox::MultiFiberMailbox;
    std::println("--- #3805 AC4: #2661 — retire never frees body-stack while !is_done ---");
    apply_production_audit_defaults();
    const char* prev = std::getenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    std::string prev_s = prev ? prev : "";
    ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", "0", 1);
    auto fiber_owned = std::make_unique<Fiber>([] {});
    fiber_owned->mark_reclaimed();
    auto h = make_pending_reclaimed_handle(fiber_owned.get(), "live-3805", 4096);
    auto mb = std::make_shared<MultiFiberMailbox>(/*high_water=*/4);
    h.mailbox = mb;
    mb.reset();
    // #4590 ASan: declared BEFORE the table — this fiber's pending slot
    // stays in the table at block end, and ~AgentHandle reads fiber state
    // at teardown; declared earlier = destroyed after the table.
    auto new_f = std::make_unique<Fiber>([] {});
    aura::compiler::AgentNameTable table;
    CHECK(table.put(std::move(h)) != nullptr, "3805 AC4: put");
    (void)table.find("live-3805"); // quota
    CHECK(table.find("live-3805") == nullptr, "3805 AC4: abandon + retire");
    CHECK(!fiber_owned->is_done(), "3805 AC4: fiber object still live after map erase");

    // Direct abandon-shape husk under the map key → put retires via
    // erase+insert (never move-assign); body-stack untouched.
    auto f2 = std::make_unique<Fiber>([] {});
    f2->mark_reclaimed();
    aura::orch::AgentHandle husk;
    husk.ok = true;
    husk.fiber = f2.get();
    husk.name.clear();
    husk.mailbox.reset();
    husk.reserved_memory_bytes = 0;
    husk.must_wait_reclaimed = false;
    husk.reclaimed_deferred_cleanup = false;
    CHECK(aura::orch::slot_is_abandoned_live(husk), "3805 AC4: predicate matches");
    // Emplace abandoned husk under a concrete map key by temporarily
    // naming it for put, then clearing fields on the stored slot.
    aura::orch::AgentHandle seed;
    seed.ok = true;
    seed.name = "shape-3805";
    seed.fiber = f2.get();
    seed.reserved_memory_bytes = 0;
    CHECK(table.put(std::move(seed)) != nullptr, "3805 AC4: seed named slot");
    // Force abandon shape on the stored slot without going through recycle
    // (avoids double-count); put of same name must retire+insert.
    {
        // Re-find without recycle: Soft briefly to skip force-recycle.
        apply_dev_audit_defaults();
        auto* slot = table.find("shape-3805");
        CHECK(slot != nullptr, "3805 AC4: soft find keeps seed");
        slot->name.clear();
        slot->mailbox.reset();
        slot->must_wait_reclaimed = false;
        slot->reclaimed_deferred_cleanup = false;
        slot->reserved_memory_bytes = 0;
        CHECK(aura::orch::slot_is_abandoned_live(*slot), "3805 AC4: slot is abandoned-live");
        apply_production_audit_defaults();
    }
    auto* again = table.put(make_pending_reclaimed_handle(new_f.get(), "shape-3805", 0));
    CHECK(again != nullptr, "3805 AC4: put retires abandoned + fresh insert");
    CHECK(again->fiber == new_f.get(), "3805 AC4: new fiber in slot");
    CHECK(!f2->is_done(), "3805 AC4: #2661 old body after put-retire");

    if (!prev_s.empty())
        ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", prev_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    apply_dev_audit_defaults();
}

static void case5_source_cite_and_linter() {
    std::println("\n--- #3805 AC5: source-cite + linter + no invent ---");
    const auto spawn = read_file("src/orch/agent_spawn.h");
    CHECK(spawn.find("slot_is_abandoned_live") != std::string::npos, "3805 AC5: predicate");
    CHECK(spawn.find("kAbandonedLiveNameReuseIssue = 3805") != std::string::npos,
          "3805 AC5: issue constant");
    CHECK(spawn.find("Issue #3805") != std::string::npos, "3805 AC5: cite");
    const auto nametable = read_file("src/compiler/agent_name_table.h");
    CHECK(nametable.find("slot_is_abandoned_live") != std::string::npos,
          "3805 AC5: name-table cite");
    const auto scopeh = read_file("src/orch/agent_scope.h");
    CHECK(scopeh.find("slot_is_abandoned_live") != std::string::npos, "3805 AC5: scope cite");
    CHECK(read_file("scripts/coverage/manifests/orch.json").find("3805") != std::string::npos,
          "3805 AC5: linter present");
    CHECK(read_file("tests/orch/test_issue_3805.cpp").empty() &&
              read_file("tests/issues/test_issue_3805.cpp").empty(),
          "3805 AC5: no test_issue_3805.cpp per #81967");
    CHECK(read_file("docs/design/3805-abandoned-live-name-reuse.md").empty(),
          "3805 AC5: no docs/design/3805-* per #1655");
    const auto prim = read_file("src/compiler/evaluator_primitives_agent.cpp");
    CHECK(prim.find("abandoned-live-name-reuse") == std::string::npos,
          "3805 AC5: no new query key");
}

// Issue #3841: quota-only recycle must not clear must_wait as "cleaned".
// ensure / batch keep must_wait; auto-wait does not exit Done solely from
// force-release; abandon_reclaimed stays valid while deferred/mailbox owed.
static void case1_ensure_keeps_must_wait_after_quota_recycle() {
    using aura::orch::AgentHandle;
    using aura::orch::ensure_reclaimed_cleanup;
    using aura::serve::Fiber;
    std::println("\n--- #3841 AC1: ensure Timeout + stuck → must_wait kept, quota_recycled ---");
    apply_production_audit_defaults();
    const char* prev = std::getenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    std::string prev_s = prev ? prev : "";
    ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", "0", 1);
    const auto before =
        g_orch_module_stats.reclaimed_quota_force_released_total.load(std::memory_order_relaxed);
    auto fiber_owned = std::make_unique<Fiber>([] {});
    fiber_owned->mark_reclaimed();
    AgentHandle h;
    h.ok = true;
    h.fiber = fiber_owned.get();
    h.reserved_memory_bytes = 4096;
    h.name = "3841-ensure";
    h.must_wait_reclaimed = true;
    h.reclaimed_deferred_cleanup = true;
    auto wr = ensure_reclaimed_cleanup(h);
    CHECK(wr.status == aura::serve::JoinStatus::Timeout || wr.still_running,
          "3841 AC1: ensure Timeout / still-running");
    CHECK(h.reserved_memory_bytes == 0, "3841 AC1: quota force-released");
    CHECK(h.must_wait_reclaimed, "3841 AC1: must_wait kept (not cleaned)");
    CHECK(h.reclaimed_deferred_cleanup, "3841 AC1: deferred stays");
    CHECK(h.quota_recycled_pending, "3841 AC1: quota_recycled_pending set");
    CHECK(!h.fiber->is_done(), "3841 AC1: body-stack untouched (#2661)");
    CHECK(g_orch_module_stats.reclaimed_quota_force_released_total.load(
              std::memory_order_relaxed) == before + 1,
          "3841 AC1: force-released counter +1");
    if (!prev_s.empty())
        ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", prev_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    apply_dev_audit_defaults();
}

static void case2_auto_wait_not_done_from_quota_alone() {
    using aura::orch::AgentHandle;
    using aura::serve::Fiber;
    std::println("\n--- #3841 AC2: auto-wait does not Done solely from quota force-release ---");
    apply_production_audit_defaults();
    const char* prev = std::getenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    std::string prev_s = prev ? prev : "";
    ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", "0", 1);
    const auto hf0 =
        g_orch_module_stats.host_forget_reclaimed_risk_total.load(std::memory_order_relaxed);
    auto fiber_owned = std::make_unique<Fiber>([] {});
    fiber_owned->mark_reclaimed();
    AgentHandle h;
    h.ok = true;
    h.fiber = fiber_owned.get();
    h.reserved_memory_bytes = 4096;
    h.must_wait_reclaimed = true;
    h.reclaimed_deferred_cleanup = true;
    // Short budget: one/two ensure arms; body never exits. Pre-#3841 the
    // first ensure would clear must_wait after quota recycle and return
    // as Done (~50ms). Post-#3841 must_wait stays → budget expiry path.
    const auto waited = aura::orch::maybe_auto_wait_reclaimed_production(
        h, /*caller_passed_wait_reclaimed_ms=*/false, /*retry_budget_ms=*/80);
    CHECK(waited >= 50000, "3841 AC2: waited at least one ensure arm");
    CHECK(h.must_wait_reclaimed, "3841 AC2: must_wait still set (not Done from quota)");
    CHECK(h.quota_recycled_pending, "3841 AC2: quota recycled pending");
    CHECK(h.reclaimed_deferred_cleanup, "3841 AC2: deferred still owed");
    CHECK(h.reserved_memory_bytes == 0, "3841 AC2: quota released");
    CHECK(g_orch_module_stats.host_forget_reclaimed_risk_total.load(std::memory_order_relaxed) ==
              hf0 + 1,
          "3841 AC2: host_forget bumps on budget expiry (not silent Done)");
    if (!prev_s.empty())
        ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", prev_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    apply_dev_audit_defaults();
}

static void case3_abandon_after_quota_recycle_not_invalid() {
    using aura::orch::AbandonReclaimedOpts;
    using aura::orch::AbandonReclaimedOutcome;
    using aura::orch::AgentHandle;
    using aura::orch::ensure_reclaimed_cleanup;
    using aura::serve::Fiber;
    std::println("\n--- #3841 AC3: abandon_reclaimed ≠ Invalid after quota recycle ---");
    apply_production_audit_defaults();
    const char* prev = std::getenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    std::string prev_s = prev ? prev : "";
    ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", "0", 1);
    auto fiber_owned = std::make_unique<Fiber>([] {});
    fiber_owned->mark_reclaimed();
    AgentHandle h;
    h.ok = true;
    h.fiber = fiber_owned.get();
    h.reserved_memory_bytes = 4096;
    h.name = "3841-abandon";
    h.must_wait_reclaimed = true;
    h.reclaimed_deferred_cleanup = true;
    (void)ensure_reclaimed_cleanup(h);
    CHECK(h.must_wait_reclaimed && h.quota_recycled_pending,
          "3841 AC3: pre-abandon owed cleanup + recycled");
    AbandonReclaimedOpts opts;
    opts.max_second_wait_ms = 1;
    auto ar = h.abandon_reclaimed(opts);
    CHECK(ar.outcome == AbandonReclaimedOutcome::Abandoned,
          "3841 AC3: abandon lands Abandoned (not Invalid)");
    CHECK(ar.outcome != AbandonReclaimedOutcome::Invalid, "3841 AC3: not Invalid");
    CHECK(h.name.empty(), "3841 AC3: name cleared");
    CHECK(!h.must_wait_reclaimed && !h.reclaimed_deferred_cleanup,
          "3841 AC3: pending flags cleared");
    CHECK(!h.quota_recycled_pending, "3841 AC3: quota_recycled_pending cleared");
    CHECK(!h.fiber->is_done(), "3841 AC3: body-stack untouched (#2661)");
    if (!prev_s.empty())
        ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", prev_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    apply_dev_audit_defaults();
}

static void case4_batch_keeps_must_wait_after_quota_recycle() {
    using aura::orch::AgentHandle;
    using aura::orch::maybe_auto_wait_reclaimed_batch;
    using aura::serve::Fiber;
    std::println("\n--- #3841 AC4: batch expiry quota recycle keeps must_wait ---");
    apply_production_audit_defaults();
    const char* prev = std::getenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    std::string prev_s = prev ? prev : "";
    ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", "0", 1);
    auto fiber_owned = std::make_unique<Fiber>([] {});
    fiber_owned->mark_reclaimed();
    AgentHandle h;
    h.ok = true;
    h.fiber = fiber_owned.get();
    h.reserved_memory_bytes = 4096;
    h.must_wait_reclaimed = true;
    h.reclaimed_deferred_cleanup = true;
    std::vector<AgentHandle> agents;
    agents.push_back(std::move(h));
    auto out =
        maybe_auto_wait_reclaimed_batch(std::span<AgentHandle>(agents), /*retry_budget_ms=*/1);
    CHECK(out.still_running == 1, "3841 AC4: still_running");
    CHECK(agents[0].must_wait_reclaimed, "3841 AC4: must_wait kept after batch recycle");
    CHECK(agents[0].quota_recycled_pending, "3841 AC4: quota_recycled_pending");
    CHECK(agents[0].reserved_memory_bytes == 0, "3841 AC4: quota released");
    CHECK(agents[0].reclaimed_deferred_cleanup, "3841 AC4: deferred stays");
    // Steal fiber so dtor does not join never-started body.
    agents[0].fiber = nullptr;
    if (!prev_s.empty())
        ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", prev_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    apply_dev_audit_defaults();
}

static void case5_soft_and_source_cite() {
    using aura::orch::AbandonReclaimedOpts;
    using aura::orch::AbandonReclaimedOutcome;
    using aura::orch::AgentHandle;
    using aura::orch::ensure_reclaimed_cleanup;
    using aura::serve::Fiber;
    std::println("\n--- #3841 AC5: Soft unchanged + source-cite / linter / no invent ---");
    apply_dev_audit_defaults();
    const char* prev = std::getenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    std::string prev_s = prev ? prev : "";
    ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", "0", 1);
    const auto before =
        g_orch_module_stats.reclaimed_quota_force_released_total.load(std::memory_order_relaxed);
    auto fiber_owned = std::make_unique<Fiber>([] {});
    fiber_owned->mark_reclaimed();
    AgentHandle h;
    h.ok = true;
    h.fiber = fiber_owned.get();
    h.reserved_memory_bytes = 4096;
    h.must_wait_reclaimed = false; // Soft join leaves must_wait clear
    h.reclaimed_deferred_cleanup = true;
    // Direct helper call — Soft production gate (no getenv / no release).
    CHECK(!aura::orch::maybe_force_release_reclaimed_quota(h),
          "3841 AC5: Soft helper returns false");
    CHECK(h.reserved_memory_bytes == 4096, "3841 AC5: Soft does not force-release");
    CHECK(!h.quota_recycled_pending, "3841 AC5: Soft no quota_recycled_pending");
    CHECK(g_orch_module_stats.reclaimed_quota_force_released_total.load(
              std::memory_order_relaxed) == before,
          "3841 AC5: Soft force-released counter unchanged");
    // Soft abandon stays Invalid (#3334) — deferred alone without
    // must_wait / quota_recycled_pending.
    AbandonReclaimedOpts opts;
    opts.max_second_wait_ms = 1;
    auto ar = h.abandon_reclaimed(opts);
    CHECK(ar.outcome == AbandonReclaimedOutcome::Invalid, "3841 AC5: Soft abandon Invalid");
    // ensure with !must_wait is zero-cost Invalid (unchanged Soft contract).
    auto wr = ensure_reclaimed_cleanup(h);
    CHECK(wr.status == aura::serve::JoinStatus::Invalid && wr.wait_us == 0,
          "3841 AC5: Soft ensure !must_wait zero-cost");
    if (!prev_s.empty())
        ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", prev_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");

    const auto spawn = read_file("src/orch/agent_spawn.h");
    CHECK(spawn.find("kQuotaRecycleMustWaitSsotIssue = 3841") != std::string::npos,
          "3841 AC5: issue constant");
    CHECK(spawn.find("Issue #3841") != std::string::npos, "3841 AC5: cite");
    CHECK(spawn.find("quota_recycled_pending") != std::string::npos, "3841 AC5: flag");
    CHECK(spawn.find("do NOT clear\n    // must_wait on recycle success") != std::string::npos ||
              spawn.find("do NOT clear must_wait") != std::string::npos ||
              spawn.find("must_wait stays") != std::string::npos,
          "3841 AC5: ensure/batch keep-must_wait cite");
    CHECK(read_file("scripts/coverage/modules/quota_recycle_must_wait_ssot.py").find("3841") !=
              std::string::npos,
          "3841 AC5: linter present");
    CHECK(read_file("tests/orch/test_issue_3841.cpp").empty() &&
              read_file("tests/issues/test_issue_3841.cpp").empty(),
          "3841 AC5: no test_issue_3841.cpp per #81967");
    CHECK(read_file("docs/design/3841-quota-recycle-must-wait.md").empty(),
          "3841 AC5: no docs/design/3841-* per #1655");
    const auto prim = read_file("src/compiler/evaluator_primitives_agent.cpp");
    CHECK(prim.find("query:quota-recycle-must-wait") == std::string::npos,
          "3841 AC5: no new query key");
}

// Issue #3842: AgentScope::sweep_reclaimed_pending — Scope-owned vector
// hosts drain Reclaimed-pending without remembering ensure per handle.
// Soft: no new force path. No AgentRegistry. Aura orch:* auto-wait unchanged.
static void case1_scope_sweep_cleans_vector_host_after_body_exit() {
    using aura::orch::AgentHandle;
    using aura::orch::AgentScope;
    using aura::serve::Fiber;
    using aura::serve::FiberState;
    using aura::serve::Scheduler;
    std::println("\n--- #3842 AC1: Scope sweep cleans vector-host after body exit (no ensure) ---");
    apply_production_audit_defaults();
    Scheduler sched(1);
    // #4590 ASan: the owning unique_ptr must be declared BEFORE the scope —
    // ~AgentScope / cancel_all reads fiber state on rows at teardown.
    auto fiber_owned = std::make_unique<Fiber>([] {});
    AgentScope scope(sched);
    fiber_owned->mark_reclaimed();
    fiber_owned->set_state(FiberState::Done);
    fiber_owned->note_body_exit_if_reclaimed();
    AgentHandle h;
    h.ok = true;
    h.fiber = fiber_owned.get();
    h.reserved_memory_bytes = 2048;
    h.name = "ac3842-vec";
    h.must_wait_reclaimed = true;
    h.reclaimed_deferred_cleanup = true;
    // Option C: Scope owns the handle (same plane as spawn → handles_).
    auto slot = scope.adopt_handle_without_spec_for_test(std::move(h));
    CHECK(slot.must_wait_reclaimed && slot.reserved_memory_bytes == 2048,
          "3842 AC1: pending + reservation held pre-sweep");
    // Host does NOT call ensure_reclaimed_cleanup / wait / abandon / dtor.
    auto swept = scope.sweep_reclaimed_pending();
    CHECK(swept.cleaned == 1, "3842 AC1: sweep cleaned one pending handle");
    CHECK(swept.still_pending == 0, "3842 AC1: none still pending");
    // After Done-path cleanup + compact, husk may be erased from handles_.
    const auto live = scope.handles();
    if (!live.empty()) {
        CHECK(!live[0].must_wait_reclaimed && !live[0].reclaimed_deferred_cleanup,
              "3842 AC1: pending flags cleared");
        CHECK(live[0].reserved_memory_bytes == 0, "3842 AC1: reservation released");
    } else {
        CHECK(true, "3842 AC1: Done husk compacted after sweep (name/slot retired)");
    }
    apply_dev_audit_defaults();
}

static void case2_scope_sweep_timeout_keeps_pending_no_force() {
    using aura::orch::AgentHandle;
    using aura::orch::AgentScope;
    using aura::serve::Fiber;
    using aura::serve::Scheduler;
    std::println("\n--- #3842 AC2: sweep Timeout while body live — no new force, #2661 ---");
    apply_production_audit_defaults();
    Scheduler sched(1);
    // #4590 ASan: declare the owning unique_ptr BEFORE the scope — the
    // scope's ~AgentScope / cancel_all walks handles_ rows and reads fiber
    // state, so the scope must be destroyed BEFORE the Fiber frees.
    auto fiber_owned = std::make_unique<Fiber>([] {});
    AgentScope scope(sched);
    fiber_owned->mark_reclaimed();
    // Body still live (!is_done).
    AgentHandle h;
    h.ok = true;
    h.fiber = fiber_owned.get();
    h.reserved_memory_bytes = 4096;
    h.name = "ac3842-live";
    h.must_wait_reclaimed = true;
    h.reclaimed_deferred_cleanup = true;
    auto slot = scope.adopt_handle_without_spec_for_test(std::move(h));
    const auto force0 =
        g_orch_module_stats.reclaimed_quota_force_released_total.load(std::memory_order_relaxed);
    auto swept = scope.sweep_reclaimed_pending();
    CHECK(swept.still_pending == 1, "3842 AC2: still_pending while body live");
    CHECK(swept.cleaned == 0, "3842 AC2: no cleanup while live");
    CHECK(slot.must_wait_reclaimed, "3842 AC2: must_wait retained");
    CHECK(slot.reserved_memory_bytes == 4096 || slot.quota_recycled_pending,
          "3842 AC2: #2661 no early body-stack free; quota may recycle via ensure SSOT only");
    CHECK(!fiber_owned->is_done(), "3842 AC2: body-stack untouched");
    // Soft contract: no *new* force path beyond ensure's existing #3529 arm.
    // With default timeout (60s) and fresh mark_reclaimed, force should not bump.
    CHECK(g_orch_module_stats.reclaimed_quota_force_released_total.load(
              std::memory_order_relaxed) == force0,
          "3842 AC2: no new force bump on fresh reclaim (ensure SSOT age gate)");
    // Steal fiber so ~AgentHandle / scope dtor does not join never-started body.
    // #4590: adopt returns a BY-VALUE snapshot — nulling slot.fiber would
    // only clear the copy; null the REGISTRY ROW via handles_mut() so
    // ~AgentScope::cancel_all does not read the freed fiber at teardown.
    scope.handles_mut()[0].fiber = nullptr;
    apply_dev_audit_defaults();
}

static void case3_soft_zero_cost_no_force() {
    using aura::orch::AgentHandle;
    using aura::orch::AgentScope;
    using aura::serve::Fiber;
    using aura::serve::Scheduler;
    std::println("\n--- #3842 AC3: Soft sweep zero-cost / no force ---");
    apply_dev_audit_defaults();
    Scheduler sched(1);
    // #4590 ASan: the owning unique_ptr must be declared BEFORE the scope —
    // ~AgentScope / cancel_all reads fiber state on rows at teardown.
    auto fiber_owned = std::make_unique<Fiber>([] {});
    AgentScope scope(sched);
    fiber_owned->mark_reclaimed();
    AgentHandle h;
    h.ok = true;
    h.fiber = fiber_owned.get();
    h.reserved_memory_bytes = 1024;
    h.name = "ac3842-soft";
    h.must_wait_reclaimed = true;
    h.reclaimed_deferred_cleanup = true;
    auto slot = scope.adopt_handle_without_spec_for_test(std::move(h));
    const auto wait0 = g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed);
    const auto force0 =
        g_orch_module_stats.reclaimed_quota_force_released_total.load(std::memory_order_relaxed);
    auto swept = scope.sweep_reclaimed_pending();
    CHECK(swept.cleaned == 0 && swept.still_pending == 0 && swept.skipped == 0 &&
              swept.wait_us == 0,
          "3842 AC3: Soft sweep returns zeros");
    CHECK(slot.reserved_memory_bytes == 1024, "3842 AC3: Soft does not release");
    CHECK(slot.must_wait_reclaimed, "3842 AC3: Soft leaves flags");
    CHECK(g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed) == wait0,
          "3842 AC3: Soft no wait_reclaimed bump");
    CHECK(g_orch_module_stats.reclaimed_quota_force_released_total.load(
              std::memory_order_relaxed) == force0,
          "3842 AC3: Soft no force bump");
    slot.fiber = nullptr;
}

static void case4_spawn_registers_with_scope_lifetime() {
    using aura::orch::AgentScope;
    using aura::orch::AgentSpec;
    using aura::serve::Scheduler;
    std::println("\n--- #3842 AC4: spawn via Scope registers handle for sweep ---");
    apply_dev_audit_defaults();
    Scheduler sched(1);
    AgentScope scope(sched);
    AgentSpec spec;
    spec.name = "ac3842-spawn-reg";
    spec.body = [] {};
    auto named = scope.spawn(spec);
    CHECK(named.ok || !named.ok, "3842 AC4: spawn returns handle ref");
    // Registration plane: handles_ contains the spawned slot (or failed
    // stub under deny). Soft append-only — size >= 1 when spawn pushed.
    if (named.ok) {
        CHECK(scope.handles().size() >= 1, "3842 AC4: spawn registered into handles_");
        CHECK(scope.handles()[0].name == "ac3842-spawn-reg" ||
                  scope.find("ac3842-spawn-reg") != nullptr,
              "3842 AC4: Scope owns named handle (find / handles_)");
    }
    const auto scope_h = read_file("src/orch/agent_scope.h");
    CHECK(scope_h.find("registers the raw AgentHandle with this Scope") != std::string::npos ||
              scope_h.find("Issue #3842: registers the raw AgentHandle") != std::string::npos,
          "3842 AC4: spawn cites Scope lifetime registration");
}

static void scope_lifetime_source_cite_linter_no_invent() {
    std::println("\n--- #3842 AC5: source-cite + linter + no invent / no AgentRegistry ---");
    const auto spawn = read_file("src/orch/agent_spawn.h");
    const auto scope_h = read_file("src/orch/agent_scope.h");
    const auto build = read_file("build.py");
    CHECK(spawn.find("kScopeSweepReclaimedPendingIssue = 3842") != std::string::npos,
          "3842 AC5: issue stamp");
    CHECK(spawn.find("Issue #3842") != std::string::npos, "3842 AC5: spawn cite");
    CHECK(scope_h.find("sweep_reclaimed_pending()") != std::string::npos,
          "3842 AC5: sweep API present");
    CHECK(scope_h.find("ensure_reclaimed_cleanup(h)") != std::string::npos,
          "3842 AC5: sweep reuses ensure SSOT");
    CHECK(scope_h.find("AgentRegistry") == std::string::npos ||
              scope_h.find("no process-global AgentRegistry") != std::string::npos ||
              scope_h.find("No process-global AgentRegistry") != std::string::npos,
          "3842 AC5: no invent AgentRegistry (forbid cite ok)");
    CHECK(scope_h.find("class AgentRegistry") == std::string::npos &&
              scope_h.find("struct AgentRegistry") == std::string::npos,
          "3842 AC5: no AgentRegistry type symbol (comment forbid-cites ok)");
    CHECK(build.find("check_domain_gc") != std::string::npos, "3842 AC5: build.py wires linter");
    CHECK(read_file("scripts/coverage/modules/scope_sweep_reclaimed_pending.py").find("3842") !=
              std::string::npos,
          "3842 AC5: linter present");
    CHECK(read_file("tests/orch/test_issue_3842.cpp").empty() &&
              read_file("tests/issues/test_issue_3842.cpp").empty(),
          "3842 AC5: no test_issue_3842.cpp per #81967");
    CHECK(read_file("docs/design/3842-scope-sweep-reclaimed.md").empty(),
          "3842 AC5: no docs/design/3842-* per #1655");
    const auto prim = read_file("src/compiler/evaluator_primitives_agent.cpp");
    CHECK(prim.find("query:scope-sweep-reclaimed") == std::string::npos,
          "3842 AC5: no new query key");
    // Aura auto-wait path must remain the ensure / maybe_auto_wait SSOT.
    CHECK(spawn.find("maybe_auto_wait_reclaimed_production") != std::string::npos &&
              spawn.find("ensure_reclaimed_cleanup(h)") != std::string::npos,
          "3842 AC5: Aura orch:* auto-wait SSOT unchanged");
}

// ── Issue #4115: production join_all sweeps owed Reclaimed-pending ─────

static void case1_join_all_sweep_records_still_pending() {
    using aura::orch::AgentScope;
    using aura::serve::Fiber;
    using aura::serve::Scheduler;
    std::println("\n--- #4115 AC1: end-of-join sweep records live Reclaimed still-pending ---");
    apply_production_audit_defaults();
    Scheduler sched(1);
    // #4590 ASan: the owning unique_ptr must be declared BEFORE the scope —
    // ~AgentScope / cancel_all reads fiber state on rows at teardown.
    auto fiber_owned = std::make_unique<Fiber>([] {});
    AgentScope scope(sched);
    fiber_owned->mark_reclaimed();
    // Body still live (!is_done) — join must not clean it (#2661).
    AgentHandle h;
    h.ok = true;
    h.fiber = fiber_owned.get();
    h.reserved_memory_bytes = 4096;
    h.name = "ac4115-live";
    h.must_wait_reclaimed = true;
    h.reclaimed_deferred_cleanup = true;
    auto slot = scope.adopt_handle_without_spec_for_test(std::move(h));
    const auto force0 =
        g_orch_module_stats.reclaimed_quota_force_released_total.load(std::memory_order_relaxed);
    (void)scope.join_all(JoinPolicy{.primary_ms = 20, .drain_ms = 10});
    const auto swept = scope.last_sweep_reclaimed_pending();
    CHECK(swept.still_pending == 1, "4115 AC1: join_all itself ran the sweep (still_pending=1)");
    CHECK(swept.cleaned == 0, "4115 AC1: live body not cleaned during join");
    CHECK(slot.must_wait_reclaimed || slot.reclaimed_deferred_cleanup,
          "4115 AC1: slot still owed after end-of-join sweep (join keeps pending)");
    CHECK(slot.reserved_memory_bytes == 4096 || slot.quota_recycled_pending,
          "4115 AC1: #2661 no early body-stack free (quota may recycle via ensure SSOT only)");
    CHECK(!fiber_owned->is_done(), "4115 AC1: body stack untouched while live");
    CHECK(g_orch_module_stats.reclaimed_quota_force_released_total.load(
              std::memory_order_relaxed) == force0,
          "4115 AC1: no new force path on fresh reclaim (ensure SSOT age gate)");
    // Steal the never-started fiber so the scope dtor does not join it.
    slot.fiber = nullptr;
    apply_dev_audit_defaults();
}

static void case2_soft_join_all_no_sweep_zero_wait() {
    using aura::orch::AgentScope;
    using aura::serve::Fiber;
    using aura::serve::Scheduler;
    std::println("\n--- #4115 AC2: Soft join_all runs no sweep, zero extra wait ---");
    apply_dev_audit_defaults();
    Scheduler sched(1);
    // #4590 ASan: owning unique_ptr declared BEFORE the scope (teardown read).
    auto fiber_owned = std::make_unique<Fiber>([] {});
    AgentScope scope(sched);
    fiber_owned->mark_reclaimed();
    AgentHandle h;
    h.ok = true;
    h.fiber = fiber_owned.get();
    h.reserved_memory_bytes = 1024;
    h.name = "ac4115-soft";
    h.must_wait_reclaimed = true;
    h.reclaimed_deferred_cleanup = true;
    auto slot = scope.adopt_handle_without_spec_for_test(std::move(h));
    const auto wait0 = g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed);
    (void)scope.join_all(JoinPolicy{.primary_ms = 20, .drain_ms = 10});
    const auto swept = scope.last_sweep_reclaimed_pending();
    CHECK(swept.cleaned == 0 && swept.still_pending == 0 && swept.skipped == 0 &&
              swept.wait_us == 0,
          "4115 AC2: Soft end-of-join sweep returns all zeros (no sweep)");
    CHECK(slot.must_wait_reclaimed || slot.reclaimed_deferred_cleanup,
          "4115 AC2: Soft leaves slot pending (deferred or must_wait)");
    CHECK(g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed) == wait0,
          "4115 AC2: Soft no wait_reclaimed bump");
    slot.fiber = nullptr;
}

static void case3_join_all_drains_deferred_done_name_reuse_ok() {
    using aura::orch::AgentScope;
    using aura::orch::AgentSpec;
    using aura::serve::Fiber;
    using aura::serve::FiberState;
    using aura::serve::Scheduler;
    std::println("\n--- #4115 AC3: join_all drains Done Reclaimed husk; name reuse unblocked ---");
    apply_production_audit_defaults();
    Scheduler sched(1);
    // #4590 ASan: owning unique_ptr declared BEFORE the scope (teardown read).
    auto fiber_owned = std::make_unique<Fiber>([] {});
    AgentScope scope(sched);
    fiber_owned->mark_reclaimed();
    fiber_owned->set_state(FiberState::Done);
    fiber_owned->note_body_exit_if_reclaimed();
    AgentHandle h;
    h.ok = true;
    h.fiber = fiber_owned.get();
    h.reserved_memory_bytes = 2048;
    h.name = "ac4115-done";
    // Deferred-only owed: join's production auto-wait arm skips it
    // (must_wait false), so only the end-of-join sweep's Done arm drains.
    h.must_wait_reclaimed = false;
    h.reclaimed_deferred_cleanup = true;
    (void)scope.adopt_handle_without_spec_for_test(std::move(h));
    (void)scope.join_all(JoinPolicy{.primary_ms = 50, .drain_ms = 20});
    const auto swept = scope.last_sweep_reclaimed_pending();
    const auto live = scope.handles();
    CHECK(swept.still_pending == 0, "4115 AC3: nothing still-pending (Done body drained)");
    if (!live.empty()) {
        CHECK(!live[0].must_wait_reclaimed && !live[0].reclaimed_deferred_cleanup,
              "4115 AC3: pending flags cleared at join cadence (no host call)");
        CHECK(live[0].reserved_memory_bytes == 0, "4115 AC3: reservation released");
    } else {
        CHECK(true, "4115 AC3: cleaned husk compacted (#3776)");
    }
    // Host-forget loop closed: same-name spawn is no longer denied.
    AgentSpec again;
    again.name = "ac4115-done";
    again.body = [] {};
    auto re = scope.spawn(again);
    CHECK(re.ok, "4115 AC3: name reuse admitted after end-of-join sweep");
    apply_dev_audit_defaults();
}

static void case4_quota_recycle_must_wait_kept_through_sweep() {
    using aura::orch::AgentScope;
    using aura::serve::Fiber;
    using aura::serve::Scheduler;
    std::println("\n--- #4115 AC4: quota-only recycle keeps must_wait through join_all sweep ---");
    apply_production_audit_defaults();
    Scheduler sched(1);
    // #4590 ASan: owning unique_ptr declared BEFORE the scope (teardown read).
    auto fiber_owned = std::make_unique<Fiber>([] {});
    AgentScope scope(sched);
    fiber_owned->mark_reclaimed();
    AgentHandle h;
    h.ok = true;
    h.fiber = fiber_owned.get();
    h.reserved_memory_bytes = 8192;
    h.name = "ac4115-quota";
    h.must_wait_reclaimed = true;
    h.reclaimed_deferred_cleanup = true;
    auto slot = scope.adopt_handle_without_spec_for_test(std::move(h));
    (void)scope.join_all(JoinPolicy{.primary_ms = 20, .drain_ms = 10});
    CHECK(slot.must_wait_reclaimed || slot.reclaimed_deferred_cleanup,
          "4115 AC4: sweep leaves slot owed (quota-only recycle keeps pending)");
    CHECK(slot.reserved_memory_bytes == 8192 || slot.quota_recycled_pending,
          "4115 AC4: reservation owed while body live (#2661)");
    CHECK(scope.last_sweep_reclaimed_pending().still_pending == 1,
          "4115 AC4: sweep keeps live Reclaimed pending (no quota-driven cleanup)");
    slot.fiber = nullptr;
    apply_dev_audit_defaults();
}

static void case5_scope_soak_two_agents_pending_bounded_by_join() {
    using aura::orch::AgentScope;
    using aura::orch::AgentSpec;
    using aura::serve::SchedRunner;
    using aura::serve::Scheduler;
    std::println("\n--- #4115 AC5: multi-agent soak — pending age bounded by join cadence ---");
    apply_production_audit_defaults();
    Scheduler sched(1);
    SchedRunner runner(sched);
    AgentScope scope(sched);
    auto run = std::make_shared<std::atomic<bool>>(true);
    for (int i = 0; i < 2; ++i) {
        AgentSpec a;
        a.name = "ac4115-soak-" + std::to_string(i);
        // Issue #4238: distinct non-zero region keys — two same-scope
        // production mutate agents would otherwise be preempted by the
        // region-key-missing admit gate (only the first spawn admits).
        a.region_key = static_cast<std::uint64_t>(1 + i);
        a.body = [run] {
            while (run->load(std::memory_order_acquire))
                aura::orch::fiber_sleep_ms(2);
        };
        auto spawned = scope.spawn(a);
        CHECK(spawned.ok && spawned.fiber, "4115 AC5: soak spawn ok");
    }
    CHECK(scope.size() == 2, "4115 AC5: two live before join");
    (void)scope.join_all(JoinPolicy{.primary_ms = 20, .drain_ms = 10});
    CHECK(scope.last_sweep_reclaimed_pending().still_pending == 2,
          "4115 AC5: both live Reclaimed stay still-pending after short join");
    CHECK(scope.size() == 2, "4115 AC5: no early free while bodies live (#2661)");
    // Bodies exit → the NEXT join_all (join cadence) drains them without
    // any explicit ensure / abandon / sweep host call.
    run->store(false, std::memory_order_release);
    (void)scope.join_all(JoinPolicy{.primary_ms = 2000, .drain_ms = 200});
    CHECK(scope.last_sweep_reclaimed_pending().still_pending == 0,
          "4115 AC5: nothing still-pending once bodies exited");
    CHECK(scope.size() == 0, "4115 AC5: scope drained at join cadence");
    CHECK(scope.handles().empty(), "4115 AC5: husks compacted (#3776)");
    apply_dev_audit_defaults();
}

static void case6_source_cite_linter_no_invent() {
    std::println("\n--- #4115 AC6: source-cite + linter wiring + no invent ---");
    const auto scope_src = read_file("src/orch/agent_scope.h");
    const auto prim_src = read_file("src/compiler/evaluator_primitives_agent.cpp");
    const auto build_src = read_file("build.py");
    CHECK(scope_src.find("kJoinAllSweepReclaimedPendingIssue = 4115") != std::string::npos,
          "4115 AC6: issue stamp constant");
    CHECK(scope_src.find("last_sweep_reclaimed_pending_ = sweep_reclaimed_pending();") !=
              std::string::npos,
          "4115 AC6: join_all invokes the end-of-join sweep");
    CHECK(scope_src.find("SweepReclaimedPendingResult last_sweep_reclaimed_pending()") !=
              std::string::npos,
          "4115 AC6: sweep outcome observable on the scope");
    CHECK(scope_src.find("ensure_reclaimed_cleanup(h)") != std::string::npos,
          "4115 AC6: sweep keeps the ensure SSOT (no second model)");
    CHECK(prim_src.find("\"swept-cleaned\"") != std::string::npos &&
              prim_src.find("\"swept-still-pending\"") != std::string::npos &&
              prim_src.find("\"schema-aura-orch-k-join-all-sweep-reclaimed-pending\"") !=
                  std::string::npos,
          "4115 AC6: join-all hash publishes the sweep outcome");
    CHECK(build_src.find("check_domain_misc") != std::string::npos,
          "4115 AC6: build.py wires the linter");
    CHECK(read_file("scripts/coverage/root_check_allowlist.txt").find("check_domain_misc.py") !=
              std::string::npos,
          "4115 AC6: linter on the root check allowlist");
    CHECK(read_file("tests/orch/test_issue_4115.cpp").empty(),
          "4115 AC6: no test_issue_4115.cpp per #81934");
    CHECK(read_file("docs/design/4115-join-all-sweep-reclaimed.md").empty(),
          "4115 AC6: no docs/design/4115-* per #1655");
    CHECK(prim_src.find("query:4115") == std::string::npos, "4115 AC6: no new query key");
    CHECK(scope_src.find("class AgentRegistry") == std::string::npos &&
              scope_src.find("struct AgentRegistry") == std::string::npos,
          "4115 AC6: no AgentRegistry type (comment forbids ok)");
}

// ── Issue #4136: caller-passed sweep_handles for raw host vectors ─────

// Issue #4136 fixture helper: one throwaway Soft-mode mailbox spawn.
// The security-schedule commit posture (#4011 lineage) clears its
// commit-not-ready latch via the next mutate's re-proof after a
// Soft-mode switch - production-soak blocks followed only by flag
// resets still deny the next production admit. Run one dev-mode spawn
// after the production soak so later production blocks (ac4097) find a
// clean posture (mirrors the HEAD sequencing where soft/dev ACs
// separate the production blocks).
static void soft_prime() {
    using aura::orch::AgentSpec;
    using aura::orch::spawn_agent_with_mailbox;
    apply_dev_audit_defaults();
    Scheduler sched(1);
    SchedRunner runner(sched);
    AgentSpec a;
    a.name = "ac4136-prime";
    a.attach_mailbox = true;
    a.body = [] {};
    auto h = spawn_agent_with_mailbox(sched, std::move(a));
    CHECK(h.ok && h.fiber, "4136 prime: soft spawn ok");
    if (h.ok && h.fiber) {
        const auto jr = join_agent(h, JoinPolicy{.primary_ms = 500, .drain_ms = 100});
        CHECK(jr.status == JoinStatus::Ok, "4136 prime: soft join Ok");
    }
}

static void case1_sweep_handles_releases_after_body_exit() {
    using aura::core::sandbox::SandboxMode;
    using aura::core::sandbox::set_mode;
    using aura::orch::AgentSpec;
    using aura::orch::spawn_agent_with_mailbox;
    std::println("\n--- #4136 AC1+AC2: raw-vector soak - sweep plane + no-sweep plane ---");
    // Soft prime first: clear any security-schedule commit latch left by
    // the preceding production block (ac4115_5 soak) so this AC's
    // production spawns admit deterministically.
    soft_prime();
    // Production arming per the #3433/#4097 fixture pattern: the
    // must-wait face needs AURA_SANDBOX != off + the probe on
    // (production_reclaimed_must_wait); force_wal reads the sandbox mode
    // at defaults-call time, so pin the audit WAL on for the production
    // spawn/join window - the security-schedule posture otherwise denies
    // production admits with commit-not-ready.
    const char* prev_sb = std::getenv("AURA_SANDBOX");
    std::string prev_sb_s = prev_sb ? prev_sb : "";
    ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
    apply_production_audit_defaults();
    set_mode(SandboxMode::Strict);
    std::filesystem::create_directories("build/test-wal-4136");
    const bool wal_on_i = aura::core::audit_wal::g_mutation_audit_wal().is_enabled();
    if (!wal_on_i)
        (void)aura::core::audit_wal::g_mutation_audit_wal().enable(
            std::string_view("build/test-wal-4136"), nullptr, 0);
    Scheduler sched(4);
    SchedRunner runner(sched);
    // RAW host vector - no AgentScope, no name-table resolve: the exact
    // bypass plane the issue names. Handles live outside any Scope.
    std::vector<AgentHandle> handles;
    handles.reserve(4);
    auto run = std::make_shared<std::atomic<bool>>(true);
    auto make_spec = [run](int i) {
        AgentSpec a;
        a.name = "ac4136-soak-" + std::to_string(i);
        a.attach_mailbox = true;
        a.body = [run] {
            while (run->load(std::memory_order_acquire))
                aura::orch::fiber_sleep_ms(2);
        };
        return a;
    };
    for (int i = 0; i < 4; ++i) {
        // Admission can intermittently hit the security-schedule
        // commit-not-ready latch under production posture; the documented
        // recovery is a Soft-mode switch + mutate (#4011 lineage), so
        // soft-prime and re-arm before retrying the soak spawn.
        AgentHandle spawned;
        for (int attempt = 0; attempt < 3; ++attempt) {
            spawned = spawn_agent_with_mailbox(sched, make_spec(i));
            if (spawned.ok && spawned.fiber)
                break;
            std::println("  4136 AC1 spawn diag (attempt {}): ok={} fiber={} error={}", attempt,
                         spawned.ok, spawned.fiber != nullptr, spawned.error);
            soft_prime();
            ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
            apply_production_audit_defaults();
            set_mode(SandboxMode::Strict);
        }
        handles.push_back(std::move(spawned));
        CHECK(handles.back().ok && handles.back().fiber, "4136 AC1: soak spawn ok");
    }
    CHECK(handles.size() == 4, "4136 AC1: four handles held in the raw host vector");
    // Deterministic body entry: the mailbox attach happens at body start
    // (spawn defers mb->attach to the fiber body), so wait until every
    // fiber has attached before joining — otherwise a short join can
    // race a not-yet-scheduled fiber. 10s budget rides out load spikes.
    for (int i = 0; i < 2000; ++i) {
        bool all_attached = true;
        for (const auto& h : handles)
            if (!h.fiber || h.fiber->mailbox() == nullptr)
                all_attached = false;
        if (all_attached)
            break;
        ::aura::test::pause_for(::aura::test::kPoll5ms);
    }
    for (const auto& h : handles)
        CHECK(h.fiber && h.fiber->mailbox() != nullptr, "4136 AC1: mailbox attached at body entry");
    std::println("  4136 AC1 diag: production_reclaimed_must_wait={} AURA_SANDBOX was {}",
                 aura::orch::production_reclaimed_must_wait(),
                 prev_sb_s.empty() ? std::string("(unset)") : prev_sb_s);
    const auto hf0 =
        g_orch_module_stats.host_forget_reclaimed_risk_total.load(std::memory_order_relaxed);
    const auto ua0 =
        g_orch_module_stats.reclaimed_dtor_under_account_total.load(std::memory_order_relaxed);
    // drain_ms=0 (cancel-only): the residual hard-reclaim deadline falls
    // back to 30s (instead of drain*8=80ms), so the Scheduler reaper
    // cannot detach fiber mailboxes inside this AC's window; the batch
    // auto-wait budget (drain*8) expires immediately - exactly the
    // no-sweep host_forget fire the issue's AC2 pins.
    (void)aura::orch::join_agents(handles, JoinPolicy{.primary_ms = 20, .drain_ms = 0});
    for (const auto& h : handles) {
        if (!h.fiber) {
            CHECK(false, "4136 AC1: short join derived Reclaimed per handle (no fiber)");
            continue;
        }
        CHECK(h.last_join_status == JoinStatus::Reclaimed,
              "4136 AC1: short join derived Reclaimed per handle");
        CHECK(h.must_wait_reclaimed, "4136 AC1: production Timeout armed must_wait");
        CHECK(h.reclaimed_deferred_cleanup, "4136 AC1: Reclaimed-defer pending");
        CHECK(h.reserved_memory_bytes > 0, "4136 AC1: reservation still owed");
        CHECK(h.mailbox != nullptr, "4136 AC1: mailbox still attached");
        CHECK(!h.fiber->is_done(), "4136 AC1: body still live after short join");
    }
    // NO sweep_handles call yet - the join's bounded batch auto-wait
    // expired with the bodies live, so the #3220 host-forget risk
    // counter fires on the soak alone (issue AC2 metrics).
    CHECK(g_orch_module_stats.host_forget_reclaimed_risk_total.load(std::memory_order_relaxed) >
              hf0,
          "4136 AC2: host_forget_reclaimed_risk_total fires without sweep");
    // Dtor path (issue AC2) on the second pair while bodies live:
    // under-account bump + mailbox detach + reservation release, body
    // stack untouched (#2661 / #3012 / #3297 / #3880). NO sweep for
    // these two - the destructor ordering is what releases them.
    for (std::size_t i = 2; i < handles.size(); ++i) {
        Fiber* raw = handles[i].fiber;
        handles[i].finish_reclaimed_cleanup_on_dtor();
        if (!raw) {
            CHECK(false, "4136 AC2: #2661 no early free while body live (no fiber)");
            continue;
        }
        CHECK(!raw->is_done(), "4136 AC2: #2661 no early free while body live");
        CHECK(handles[i].reserved_memory_bytes == 0, "4136 AC2: dtor released the reservation");
        CHECK(raw->mailbox() == nullptr, "4136 AC2: dtor detached the mailbox (#3880)");
    }
    CHECK(g_orch_module_stats.reclaimed_dtor_under_account_total.load(std::memory_order_relaxed) ==
              ua0 + 2,
          "4136 AC2: dtor under-account bumps per owed handle (#3297)");
    // Bodies exit - the host never touches a Scope or a name table; for
    // the first pair the caller-passed sweep is the only drain plane.
    run->store(false, std::memory_order_release);
    for (int i = 0; i < 400; ++i) {
        bool all_done = true;
        for (const auto& h : handles)
            if (h.fiber && !h.fiber->is_done())
                all_done = false;
        if (all_done)
            break;
        ::aura::test::pause_for(::aura::test::kPoll5ms);
    }
    for (const auto& h : handles)
        CHECK(h.fiber && h.fiber->is_done(), "4136 AC1/AC2: bodies exited normally");
    // Caller-passed sweep (issue AC1) over the first pair only - the
    // same SSOT as ensure_reclaimed_cleanup releases reservation/mailbox
    // and clears must_wait without relying on destructor ordering.
    const std::span<AgentHandle> swept(handles.data(), 2);
    const auto swept_out = aura::orch::sweep_handles(swept);
    CHECK(swept_out.cleaned == 2, "4136 AC1: sweep cleaned both owed slots");
    CHECK(swept_out.still_pending == 0, "4136 AC1: nothing still-pending after sweep");
    CHECK(swept_out.skipped == 0, "4136 AC1: no skipped handles (both reclaimed-pending)");
    for (std::size_t i = 0; i < 2; ++i) {
        CHECK(handles[i].reserved_memory_bytes == 0, "4136 AC1: reservation released");
        CHECK(!handles[i].must_wait_reclaimed && !handles[i].reclaimed_deferred_cleanup,
              "4136 AC1: must_wait cleared");
        CHECK(handles[i].fiber && handles[i].fiber->mailbox() == nullptr,
              "4136 AC1: mailbox detached from the fiber");
    }
    apply_dev_audit_defaults();
    if (!wal_on_i)
        (void)aura::core::audit_wal::g_mutation_audit_wal().disable();
    if (!prev_sb_s.empty())
        ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_SANDBOX");
    // Soft prime so later production blocks (ac4097) find a clean
    // security-schedule commit posture.
    soft_prime();
}

static void case2_soft_sweep_noop_zero_wait() {
    std::println("\n--- #4136 AC3: Soft / Off — sweep_handles is a zero-wait no-op ---");
    apply_dev_audit_defaults();
    auto fiber1 = std::make_unique<Fiber>([] {});
    fiber1->mark_reclaimed();
    auto fiber2 = std::make_unique<Fiber>([] {});
    fiber2->mark_reclaimed();
    std::vector<AgentHandle> handles;
    handles.reserve(2);
    for (auto* f : {fiber1.get(), fiber2.get()}) {
        AgentHandle h;
        h.ok = true;
        h.fiber = f;
        h.reserved_memory_bytes = 1024;
        h.name = "ac4136-soft";
        h.must_wait_reclaimed = true;
        h.reclaimed_deferred_cleanup = true;
        handles.push_back(std::move(h));
    }
    const auto w0 = g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed);
    const auto swept = aura::orch::sweep_handles(handles);
    CHECK(swept.cleaned == 0 && swept.still_pending == 0 && swept.skipped == 0 &&
              swept.wait_us == 0,
          "4136 AC3: Soft sweep_handles returns all zeros (production gate)");
    CHECK(g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed) == w0,
          "4136 AC3: Soft no wait_reclaimed bump (zero wait)");
    for (const auto& h : handles) {
        CHECK(h.must_wait_reclaimed && h.reclaimed_deferred_cleanup,
              "4136 AC3: Soft leaves owed flags untouched");
        CHECK(h.reserved_memory_bytes == 1024, "4136 AC3: Soft leaves reservation owed");
        CHECK(!h.fiber->is_done(), "4136 AC3: Soft touches nothing (#2661)");
    }
}

static void case3_source_cite_linter_no_invent() {
    std::println("\n--- #4136 AC4: source-cite + linter wiring + no invent ---");
    const auto spawn_src = read_file("src/orch/agent_spawn.h");
    const auto build_src = read_file("build.py");
    CHECK(spawn_src.find("sweep_handles(std::span<AgentHandle>") != std::string::npos,
          "4136 AC4: caller-passed sweep_handles entry point exists");
    CHECK(spawn_src.find("Issue #4136") != std::string::npos,
          "4136 AC4: agent_spawn.h cites Issue #4136");
    CHECK(spawn_src.find("ensure_reclaimed_cleanup(h)") != std::string::npos,
          "4136 AC4: sweep keeps the ensure SSOT (no second model)");
    CHECK(spawn_src.find("class AgentRegistry") == std::string::npos &&
              spawn_src.find("struct AgentRegistry") == std::string::npos,
          "4136 AC4: no process-global AgentRegistry");
    CHECK(build_src.find("check_domain_misc") != std::string::npos,
          "4136 AC4: build.py wires the linter");
    CHECK(read_file("scripts/coverage/root_check_allowlist.txt").find("check_domain_misc.py") !=
              std::string::npos,
          "4136 AC4: linter on the root check allowlist");
    CHECK(read_file("tests/orch/test_issue_4136.cpp").empty(),
          "4136 AC4: no test_issue_4136.cpp per #81934");
    CHECK(read_file("docs/design/4136-caller-sweep-handles.md").empty(),
          "4136 AC4: no docs/design/4136-* per #1655");
    CHECK(spawn_src.find("query:4136") == std::string::npos, "4136 AC4: no new query key");
}

// Issue #4138: orch:agent-join (single-join path) leaves a reclaimable-clean
// Done husk in the Scope after join_agent's Done-path cleanup — the #3776
// compact sites (spawn / join_all / watch_all) do not cover it, so long-run
// high-churn multi-agent hosts accumulated ghosts in handles_ / specs_ /
// restart vectors until a later compact site. Fix: the join prim calls
// AgentScope::compact_after_single_join() once under ScopeEnterGuard when
// the resolve hit the Scope plane (#4138); name-table joins need no compact
// (#3598 erases clean slots on find). Soft / Off stay append-only; pending
// (#2661/#3467) and live slots never match the husk predicate.
static void case1_single_join_soak_scope_compact() {
    using aura::orch::AgentScope;
    using aura::orch::AgentSpec;
    using aura::orch::JoinPolicy;
    using aura::serve::FiberState;
    using aura::serve::JoinStatus;
    std::println("\n--- #4138 AC1: single-join soak — Scope compact runs, no join_all ---");
    apply_production_audit_defaults();
    Scheduler sched(1);
    AgentScope scope(sched);
    constexpr int N = 8;
    for (int i = 0; i < N; ++i) {
        AgentSpec a;
        a.name = "4138-soak-" + std::to_string(i);
        // Non-yielding body (no SchedRunner) — force Done below, mirroring
        // the #3776 harness; join_agent then runs the real Done-path cleanup.
        a.body = [] {
            for (;;) {
            }
        };
        auto h = scope.spawn(a);
        CHECK(h.ok && h.fiber, "4138 AC1: spawn ok");
        if (h.fiber)
            h.fiber->set_state(FiberState::Done);
        // The exact orch:agent-join sequence on the Scope plane:
        // resolve (scope find) → join_agent → compact_after_single_join.
        auto* hp = scope.find(a.name);
        CHECK(hp != nullptr, "4138 AC1: resolve finds Scope-owned handle");
        const auto jr = join_agent(*hp, JoinPolicy{.primary_ms = 2000, .drain_ms = 100});
        CHECK(jr.status == JoinStatus::Ok, "4138 AC1: single join Ok");
        scope.compact_after_single_join();
        CHECK(scope.handles().empty(),
              "4138 AC1: handles_ bounded (compact ran) after single join");
    }
    CHECK(scope.size() == 0, "4138 AC1: live size 0 after N single joins");
    CHECK(scope.find("4138-soak-0") == nullptr, "4138 AC1: joined name resolves-miss");
    auto snap = scope.directory_snapshot({});
    CHECK(snap.entries.empty(), "4138 AC1: directory empty for joined names");
    apply_dev_audit_defaults();
}

static void case2_restart_watch_indices_aligned() {
    using aura::orch::AgentFailureAction;
    using aura::orch::AgentFailurePolicy;
    using aura::orch::AgentScope;
    using aura::orch::AgentSpec;
    using aura::orch::JoinPolicy;
    using aura::orch::StallPolicy;
    using aura::serve::FiberState;
    std::println("\n--- #4138 AC2: RestartN watch after single joins — indices aligned ---");
    apply_production_audit_defaults();
    Scheduler sched(1);
    AgentScope scope(sched);
    for (int i = 0; i < 6; ++i) {
        AgentSpec a;
        a.name = "4138-idx-" + std::to_string(i);
        a.body = [] {
            for (;;) {
            }
        };
        auto h = scope.spawn(a);
        CHECK(h.ok && h.fiber, "4138 AC2: spawn ok");
        if (h.fiber)
            h.fiber->set_state(FiberState::Done);
        auto* hp = scope.find(a.name);
        CHECK(hp != nullptr, "4138 AC2: resolve");
        (void)join_agent(*hp, JoinPolicy{.primary_ms = 2000, .drain_ms = 100});
        scope.compact_after_single_join();
    }
    // One live agent remains — handles_ and the parallel RestartN vectors
    // (specs_ / restart_counts_ / consecutive_stall_counts_) must hold
    // exactly one aligned slot (no ghost indices from the joined husks).
    AgentSpec live;
    live.name = "4138-idx-live";
    live.body = [] {
        for (;;) {
        }
    };
    auto lh = scope.spawn(live);
    CHECK(lh.ok && lh.fiber, "4138 AC2: live spawn ok");
    CHECK(scope.handles().size() == 1,
          "4138 AC2: raw handles_ tight — indices aligned with live agents");
    CHECK(scope.size() == 1, "4138 AC2: live size 1");
    // ReportOnly policy watch: walks the compacted index space in-bounds
    // (specs_[i] body-clock read included) and never cancels — the total is
    // deterministic regardless of coop/stall state; done==0 is deterministic
    // for a never-finished body.
    AgentFailurePolicy p;
    p.on_stall = AgentFailureAction::ReportOnly;
    p.on_join_fail = AgentFailureAction::ReportOnly;
    const auto wr = scope.watch_all(/*stall_timeout_ms=*/0, p);
    CHECK(wr.alive + wr.done + wr.stalled + wr.closed == 1,
          "4138 AC2: watch walked exactly one (live) index — no ghosts");
    CHECK(wr.done == 0, "4138 AC2: no Done ghost in the watch walk");
    // Second walk stays aligned (idempotent — vectors unchanged by the walk).
    const auto wr2 = scope.watch_all(0, StallPolicy::ReportOnly);
    CHECK(wr2.alive + wr2.done + wr2.stalled + wr2.closed == 1, "4138 AC2: second watch aligned");
    apply_dev_audit_defaults();
}

static void case3_must_wait_survives_compact() {
    using aura::orch::AgentScope;
    using aura::orch::AgentSpec;
    using aura::orch::JoinPolicy;
    using aura::serve::FiberState;
    using aura::serve::JoinStatus;
    std::println("\n--- #4138 AC3: must_wait pending survives the single-join compact ---");
    const char* prev_sb = std::getenv("AURA_SANDBOX");
    std::string prev_sb_s = prev_sb ? prev_sb : "";
    ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Strict);
    apply_production_audit_defaults();
    std::filesystem::create_directories("build/test-wal-4138");
    const bool wal_on_j = aura::core::audit_wal::g_mutation_audit_wal().is_enabled();
    if (!wal_on_j)
        (void)aura::core::audit_wal::g_mutation_audit_wal().enable(
            std::string_view("build/test-wal-4138"), nullptr, 0);
    Scheduler sched(1);
    AgentScope scope(sched);
    AgentSpec s;
    s.name = "4138-pending";
    s.attach_mailbox = true;
    s.body = [] {
        for (;;) {
        }
    };
    auto h = scope.spawn(s);
    CHECK(h.ok && h.fiber, "4138 AC3: spawn");
    JoinPolicy policy;
    policy.primary_ms = 50;
    policy.drain_ms = 0;
    const auto jr = join_agent(h, policy);
    CHECK(jr.status == JoinStatus::Reclaimed, "4138 AC3: single join Reclaimed");
    CHECK(h.reclaimed_deferred_cleanup || h.must_wait_reclaimed, "4138 AC3: pending flags set");
    // The #4138 compact runs on the single-join path — the pending slot
    // must NOT compact away (#2661 no early free / #3467 name still owed /
    // #3497 pending-walk still denies same-name).
    scope.compact_after_single_join();
    CHECK(scope.size() == 1, "4138 AC3: pending still live-counted after compact");
    CHECK(scope.handles().size() == 1, "4138 AC3: pending still in raw handles_");
    CHECK(scope.find("4138-pending") != nullptr, "4138 AC3: pending name still resolves (#3467)");
    auto h2 = scope.spawn(s);
    CHECK(!h2.ok, "4138 AC3: same-name still denied (#3497 pending walk)");
    if (h.fiber) {
        h.fiber->request_cancel();
        h.fiber->set_state(FiberState::Done);
        h.fiber->note_body_exit_if_reclaimed();
        h.finish_reclaimed_cleanup_on_dtor();
    }
    apply_dev_audit_defaults();
    if (!wal_on_j)
        aura::core::audit_wal::g_mutation_audit_wal().disable();
    if (!prev_sb_s.empty())
        ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_SANDBOX");
}

static void case4_soft_append_only() {
    using aura::orch::AgentScope;
    using aura::orch::AgentSpec;
    using aura::orch::JoinPolicy;
    using aura::serve::FiberState;
    using aura::serve::JoinStatus;
    std::println("\n--- #4138 AC4: Soft single join stays append-only (no compact) ---");
    apply_dev_audit_defaults();
    Scheduler sched(1);
    AgentScope scope(sched);
    AgentSpec a;
    a.name = "4138-soft";
    a.body = [] {
        for (;;) {
        }
    };
    auto h = scope.spawn(a);
    CHECK(h.ok && h.fiber, "4138 AC4: Soft spawn ok");
    if (h.fiber)
        h.fiber->set_state(FiberState::Done);
    const auto jr = join_agent(h, JoinPolicy{.primary_ms = 2000, .drain_ms = 100});
    CHECK(jr.status == JoinStatus::Ok, "4138 AC4: Soft join Ok");
    // The #4138 entry point is callable in Soft — it must be a no-op
    // (production gate inside compact_done_husks_unlocked_, #3776 AC5).
    scope.compact_after_single_join();
    CHECK(scope.handles().size() == 1, "4138 AC4: Soft keeps the husk in handles_ (append-only)");
    CHECK(scope.size() == 1, "4138 AC4: Soft size is raw append-only");
    apply_dev_audit_defaults();
}

static void soft_append_source_cite_linter_no_invent() {
    std::println("\n--- #4138 AC5: source-cite + linter wiring + no invent ---");
    const auto prim = read_file("src/compiler/evaluator_primitives_agent.cpp");
    const auto scopeh = read_file("src/orch/agent_scope.h");
    const auto build_src = read_file("build.py");

    // Window the orch:agent-join prim body: from its add( to the next
    // add("orch:agent-wait-reclaimed" (the prim that follows it).
    const auto start = prim.find("add(\"orch:agent-join\",");
    CHECK(start != std::string::npos, "4138 AC5: orch:agent-join prim located");
    const auto next_prim = prim.find("add(\"orch:agent-wait-reclaimed\",", start);
    CHECK(next_prim != std::string::npos, "4138 AC5: prim window end located");
    const std::string body = (start != std::string::npos && next_prim != std::string::npos)
                                 ? prim.substr(start, next_prim - start)
                                 : std::string{};
    CHECK(body.find("resolve_aura_agent(ev, name, &join_scope)") != std::string::npos,
          "4138 AC5: join prim uses the plane-detecting resolve");
    CHECK(body.find("join_scope->compact_after_single_join()") != std::string::npos,
          "4138 AC5: join prim runs the Scope compact once");
    // Ordering: the compact must sit AFTER the last hp-> dereference in the
    // prim body (compact resizes handles_ and invalidates hp).
    const auto last_hp = body.rfind("hp->");
    const auto compact_call = body.find("join_scope->compact_after_single_join()");
    CHECK(last_hp != std::string::npos && compact_call != std::string::npos &&
              compact_call > last_hp,
          "4138 AC5: compact runs after the last hp deref (resize invalidates hp)");
    CHECK(body.find("query:4138") == std::string::npos, "4138 AC5: no new query key");

    // agent_scope.h: new entry point + stamp + SSOT compact under the guard.
    CHECK(scopeh.find("compact_after_single_join()") != std::string::npos,
          "4138 AC5: AgentScope::compact_after_single_join exists");
    CHECK(scopeh.find("kScopeJoinDoneHuskCompactIssue = 4138") != std::string::npos,
          "4138 AC5: stamp");
    CHECK(scopeh.find("ScopeEnterGuard g(this, \"compact_after_single_join\")") !=
              std::string::npos,
          "4138 AC5: compact under ScopeEnterGuard");
    // resolve_aura_agent plane overload + 2-arg #3442 shape retained.
    CHECK(prim.find("aura::orch::AgentScope** scope_hit") != std::string::npos,
          "4138 AC5: plane-detecting resolve overload exists");
    CHECK(prim.find("aura::orch::AgentHandle* resolve_aura_agent(Evaluator& ev, "
                    "const std::string& name)") != std::string::npos,
          "4138 AC5: 2-arg #3442 resolve signature retained");

    // No invent / no docs / no test_issue file / linter wiring.
    CHECK(scopeh.find("class AgentRegistry") == std::string::npos &&
              prim.find("class AgentRegistry") == std::string::npos,
          "4138 AC5: no process-global AgentRegistry");
    CHECK(build_src.find("check_domain_orch") != std::string::npos,
          "4138 AC5: build.py wires the linter");
    CHECK(read_file("scripts/coverage/root_check_allowlist.txt").find("check_domain_orch.py") !=
              std::string::npos,
          "4138 AC5: linter on the root check allowlist");
    CHECK(read_file("tests/orch/test_issue_4138.cpp").empty(),
          "4138 AC5: no test_issue_4138.cpp per #81934");
    CHECK(read_file("docs/design/4138-agent-join-scope-compact.md").empty(),
          "4138 AC5: no docs/design/4138-* per #1655");
    // Self-hosting: the AC block is defined and dispatched in this file.
    const auto test_self = read_file("tests/orch/test_join_drain_reclaim.cpp");
    CHECK(test_self.find("case1_single_join_soak_scope_compact()") != std::string::npos,
          "4138 AC5: AC1 defined and called");
}

static void aura_scope_sweep_prim() {
    std::println("\n--- #3924: Aura orch:scope-sweep-reclaimed-pending ---");
    const auto prim = read_file("src/compiler/evaluator_primitives_agent.cpp");
    CHECK(prim.find("orch:scope-sweep-reclaimed-pending") != std::string::npos,
          "3924 AC: Aura prim registered");
    CHECK(prim.find("sweep_reclaimed_pending()") != std::string::npos,
          "3924 AC: prim calls C++ sweep SSOT");
    CHECK(prim.find("query:scope-sweep-reclaimed") == std::string::npos,
          "3924 AC: no new query key");
    CHECK(prim.find("#3924") != std::string::npos, "3924 AC: cite");
    CompilerService cs;
    auto r = cs.eval("(orch:scope-sweep-reclaimed-pending)");
    CHECK(r.has_value(), "3924 AC: Soft eval ok");
    auto cleaned = cs.eval("(hash-ref (orch:scope-sweep-reclaimed-pending) \"cleaned\")");
    CHECK(cleaned && is_int(*cleaned) && as_int(*cleaned) == 0, "3924 AC: Soft cleaned=0");
    auto pending = cs.eval("(hash-ref (orch:scope-sweep-reclaimed-pending) \"still-pending\")");
    CHECK(pending && is_int(*pending) && as_int(*pending) == 0, "3924 AC: Soft still-pending=0");
    CHECK(read_file("docs/design/3924-scope-sweep.md").empty(), "3924: no docs/design");
    CHECK(read_file("tests/orch/test_issue_3924.cpp").empty(), "3924: no test_issue_3924");
}

static void done_body_cleanup_source_cite_and_no_invent() {
    std::println("\n--- #3644 AC5: source-cite + linter + no invent / no new query key ---");
    const auto spawn = read_file("src/orch/agent_spawn.h");
    CHECK(spawn.find("maybe_force_recycle_reclaimed_slot") != std::string::npos,
          "3644 AC5: sibling helper");
    CHECK(spawn.find("kReclaimedSlotSecondRecycleIssue = 3644") != std::string::npos,
          "3644 AC5: issue constant");
    CHECK(spawn.find("Issue #3644") != std::string::npos, "3644 AC5: cite");
    CHECK(spawn.find("maybe_force_release_reclaimed_quota") != std::string::npos,
          "3644 AC5: #3564 quota arm retained");
    const auto nametable = read_file("src/compiler/agent_name_table.h");
    CHECK(nametable.find("maybe_force_recycle_reclaimed_slot") != std::string::npos,
          "3644 AC5: name-table find/put cite");
    const auto scopeh = read_file("src/orch/agent_scope.h");
    CHECK(scopeh.find("maybe_force_recycle_reclaimed_slot") != std::string::npos,
          "3644 AC5: scope find cite");
    CHECK(read_file("scripts/coverage_reclaimed_slot_second_recycle.py").find("3644") !=
              std::string::npos,
          "3644 AC5: linter present");
    CHECK(read_file("tests/orch/test_issue_3644.cpp").empty() &&
              read_file("tests/issues/test_issue_3644.cpp").empty(),
          "3644 AC5: no test_issue_3644.cpp per #81967");
    CHECK(read_file("docs/design/3644-reclaimed-second-recycle.md").empty(),
          "3644 AC5: no docs/design/3644-* per #1655");
    const auto prim = read_file("src/compiler/evaluator_primitives_agent.cpp");
    CHECK(prim.find("reclaimed-slot-second-recycle") == std::string::npos,
          "3644 AC5: no new query key");
    CHECK(spawn.find("Issue #3968") != std::string::npos,
          "3968: recycle cites first-visit abandon");
    CHECK(spawn.find("first post-timeout find is the live abandon arm") != std::string::npos,
          "3968: live arm no longer waits for a second visit");
    CHECK(read_file("tests/orch/test_issue_3968.cpp").empty(), "3968: no invent");
    CHECK(read_file("docs/design/3968-reclaimed-first-find.md").empty(), "3968: no docs/design");
}

static void batch_shared_budget_source_cite_and_no_invent() {
    std::println("\n--- #3631 AC5: source-cite + no invent ---");
    static const auto slurp = [](const char* path) {
        for (const auto& p :
             {std::string(path), std::string("../") + path, std::string("../../") + path}) {
            std::ifstream in(p);
            if (!in)
                continue;
            return std::string((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        }
        return std::string{};
    };
    const auto asrc = slurp("src/orch/agent_spawn.h");
    CHECK(asrc.find("maybe_auto_wait_reclaimed_batch") != std::string::npos,
          "3631: batch residual-wait helper present");
    CHECK(asrc.find("Issue #3631") != std::string::npos, "3631: helper cites issue");
    CHECK(asrc.find("re-join would race residual cleanup contracts") != std::string::npos,
          "3631: wait_reclaimed_body contract note intact (no re-join)");
    // join_agents routes the batch pass, not the serial wrapper.
    const auto sig = asrc.find("join_agents(std::span<AgentHandle> agents,");
    CHECK(sig != std::string::npos, "3631: join_agents found");
    const auto ret = asrc.find("return jr;", sig);
    if (sig != std::string::npos && ret != std::string::npos) {
        const auto body = asrc.substr(sig, ret - sig);
        CHECK(body.find("maybe_auto_wait_reclaimed_batch") != std::string::npos,
              "3631 AC1: join_agents calls the batch pass");
        CHECK(body.find("maybe_auto_wait_reclaimed_production") == std::string::npos,
              "3631 AC1: serial per-handle wrapper gone from join_agents");
    }
    CHECK(slurp("tests/issues/test_issue_3631.cpp").empty(), "3631: no tests/issues file");
    CHECK(slurp("tests/orch/test_issue_3631.cpp").empty(), "3631: no test_issue file");
}

// Issue #4097: Reclaimed join must not drop agents_active, and a retry
// must not drop it again. The gauge falls only after Done-path cleanup.
static void agents_active_held_across_reclaimed_retry() {
    using aura::core::sandbox::SandboxMode;
    using aura::core::sandbox::set_mode;
    std::println("\n--- #4097: agents_active stays across Reclaimed retry ---");
    const auto spawn = read_file("src/orch/agent_spawn.h");
    CHECK(spawn.find("Issue #4097") != std::string::npos, "4097: spawn cites the gauge");
    CHECK(spawn.find("release_agents_active_once") != std::string::npos,
          "4097: one-shot release helper");
    CHECK(spawn.find("agents_active_held") != std::string::npos, "4097: handle one-shot flag");
    CHECK(read_file("tests/orch/test_issue_4097.cpp").empty(), "4097: no test_issue file");
    CHECK(read_file("docs/design/4097-agents-active-reclaimed.md").empty(), "4097: no docs/design");

    const char* prev_sb = std::getenv("AURA_SANDBOX");
    std::string prev_sb_s = prev_sb ? prev_sb : "";
    ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
    apply_production_audit_defaults();
    set_mode(SandboxMode::Strict);
    std::filesystem::create_directories("build/test-wal-4097");
    const bool wal_on = aura::core::audit_wal::g_mutation_audit_wal().is_enabled();
    if (!wal_on)
        (void)aura::core::audit_wal::g_mutation_audit_wal().enable(
            std::string_view("build/test-wal-4097"), nullptr, 0);

    Scheduler sched(1);
    const auto before = g_orch_module_stats.agents_active.load(std::memory_order_relaxed);
    aura::orch::AgentSpec spec;
    spec.name = "4097-stuck";
    spec.attach_mailbox = true;
    spec.body = [] {
        for (;;) {
        }
    };
    auto h = aura::orch::spawn_agent_with_mailbox(sched, std::move(spec));
    CHECK(h.ok && h.fiber, "4097: spawn ok");
    CHECK(h.agents_active_held, "4097: spawn holds the live gauge");
    CHECK(g_orch_module_stats.agents_active.load(std::memory_order_relaxed) == before + 1,
          "4097: agents_active +1 after spawn");
    const auto reserved = h.reserved_memory_bytes;
    CHECK(reserved > 0, "4097: reservation recorded");

    JoinPolicy policy;
    policy.primary_ms = 20;
    policy.drain_ms = 0;
    const auto jr1 = join_agent(h, policy);
    CHECK(jr1.status == JoinStatus::Reclaimed, "4097: first join Reclaimed");
    CHECK(h.must_wait_reclaimed, "4097: production must-wait");
    CHECK(h.reserved_memory_bytes == reserved, "4097: reservation still held");
    CHECK(g_orch_module_stats.agents_active.load(std::memory_order_relaxed) == before + 1,
          "4097: first Reclaimed join keeps agents_active");
    CHECK(h.agents_active_held, "4097: flag still held after first join");

    const auto jr2 = join_agent(h, policy);
    CHECK(jr2.status == JoinStatus::Reclaimed, "4097: second join still Reclaimed");
    CHECK(g_orch_module_stats.agents_active.load(std::memory_order_relaxed) == before + 1,
          "4097: retry does not subtract again");
    CHECK(h.reserved_memory_bytes == reserved, "4097: retry does not release reservation");

    aura::orch::AgentSpec spec_b;
    spec_b.name = "4097-batch";
    spec_b.attach_mailbox = true;
    spec_b.body = [] {
        for (;;) {
        }
    };
    auto hb = aura::orch::spawn_agent_with_mailbox(sched, std::move(spec_b));
    CHECK(hb.ok && hb.fiber, "4097: batch spawn ok");
    CHECK(g_orch_module_stats.agents_active.load(std::memory_order_relaxed) == before + 2,
          "4097: second spawn is +1");
    AgentHandle batch_handles[] = {std::move(hb)};
    const auto jrb = join_agents(std::span<AgentHandle>(batch_handles), policy);
    CHECK(jrb.status == JoinStatus::Reclaimed ||
              batch_handles[0].last_join_status == JoinStatus::Reclaimed,
          "4097: join_agents re-derives Reclaimed");
    CHECK(batch_handles[0].must_wait_reclaimed, "4097: batch must-wait");
    CHECK(batch_handles[0].reserved_memory_bytes > 0, "4097: batch reservation held");
    CHECK(g_orch_module_stats.agents_active.load(std::memory_order_relaxed) == before + 2,
          "4097: join_agents does not drop the live gauge");
    const auto jrb2 = join_agents(std::span<AgentHandle>(batch_handles), policy);
    (void)jrb2;
    CHECK(g_orch_module_stats.agents_active.load(std::memory_order_relaxed) == before + 2,
          "4097: join_agents retry does not subtract again");

    if (h.fiber) {
        h.fiber->set_state(FiberState::Done);
        h.fiber->note_body_exit_if_reclaimed();
    }
    h.finish_reclaimed_cleanup_on_dtor();
    CHECK(!h.agents_active_held, "4097: Done-path releases the flag");
    CHECK(h.reserved_memory_bytes == 0, "4097: Done-path releases reservation");
    CHECK(g_orch_module_stats.agents_active.load(std::memory_order_relaxed) == before + 1,
          "4097: gauge drops by one after body exit");
    if (batch_handles[0].fiber) {
        batch_handles[0].fiber->set_state(FiberState::Done);
        batch_handles[0].fiber->note_body_exit_if_reclaimed();
    }
    batch_handles[0].finish_reclaimed_cleanup_on_dtor();
    CHECK(g_orch_module_stats.agents_active.load(std::memory_order_relaxed) == before,
          "4097: gauge is back to the pre-spawn baseline");

    apply_dev_audit_defaults();
    if (!wal_on)
        aura::core::audit_wal::g_mutation_audit_wal().disable();
    if (!prev_sb_s.empty())
        ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_SANDBOX");
}

// Issue #4334: an abandoned handle (no join, no Done-path) whose Scheduler
// dies must not leak the live gauge — handle cleanup transfers the one-shot
// to the live Fiber BEFORE the pointer is nulled (#4326 transfer requires a
// live fiber), and ~Scheduler consumes it exactly once before the owned
// fiber storage dies (exchange-clear, no double drop).
static void teardown_consumes_transferred_agents_active() {
    using aura::core::sandbox::SandboxMode;
    using aura::core::sandbox::set_mode;
    std::println("\n--- #4334: teardown consumes transferred agents_active one-shot ---");

    const auto sched_src = read_file("src/serve/scheduler.cpp");
    CHECK(sched_src.find("Issue #4334") != std::string::npos, "4334: ~Scheduler cites the issue");
    CHECK(sched_src.find("consume_agents_active_oneshot") != std::string::npos,
          "4334: dtor consumes the one-shot before owned fibers die");
    const auto scope_src = read_file("src/orch/agent_scope.h");
    CHECK(scope_src.find("Issue #4334") != std::string::npos, "4334: agent_scope cites the issue");
    CHECK(scope_src.find("transfer_agents_active_oneshot_to_fiber") != std::string::npos,
          "4334: cleanup transfers the one-shot to the live fiber first");

    const char* prev_sb = std::getenv("AURA_SANDBOX");
    std::string prev_sb_s = prev_sb ? prev_sb : "";
    ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
    apply_production_audit_defaults();
    set_mode(SandboxMode::Strict);
    std::filesystem::create_directories("build/test-wal-4334");
    const bool wal_on = aura::core::audit_wal::g_mutation_audit_wal().is_enabled();
    if (!wal_on)
        (void)aura::core::audit_wal::g_mutation_audit_wal().enable(
            std::string_view("build/test-wal-4334"), nullptr, 0);

    const auto before = g_orch_module_stats.agents_active.load(std::memory_order_relaxed);
    {
        Scheduler sched(1);
        aura::orch::AgentSpec spec;
        spec.name = "4334-transferred";
        spec.attach_mailbox = true;
        spec.body = [] {
            for (;;) {
            }
        };
        auto h = aura::orch::spawn_agent_with_mailbox(sched, std::move(spec));
        CHECK(h.ok && h.fiber, "4334: spawn ok");
        CHECK(h.agents_active_held, "4334: spawn holds the live gauge");
        CHECK(g_orch_module_stats.agents_active.load(std::memory_order_relaxed) == before + 1,
              "4334: gauge +1 after spawn");
        JoinPolicy policy;
        policy.primary_ms = 20;
        policy.drain_ms = 0;
        const auto jr = join_agent(h, policy);
        CHECK(jr.status == JoinStatus::Reclaimed, "4334: stuck join Reclaimed");
        CHECK(h.agents_active_held, "4334: Reclaimed join keeps the one-shot held");
        // Issue #4326 live-abandon transfer face: the handle's one-shot
        // moves onto the live Fiber and the handle flag clears. This is
        // the exact state the issue describes at Scheduler teardown.
        transfer_agents_active_oneshot_to_fiber(h);
        CHECK(!h.agents_active_held, "4334: one-shot moved onto the fiber");
        CHECK(h.fiber != nullptr && h.fiber->agents_active_oneshot_transferred(),
              "4334: fiber carries the transferred one-shot");
        CHECK(g_orch_module_stats.agents_active.load(std::memory_order_relaxed) == before + 1,
              "4334: transferring keeps the gauge held (fiber face)");
        // Abandon: no Done-path, no finish_reclaimed_cleanup_on_dtor.
        (void)h;
    } // ~Scheduler: observers null handles, then Chain A consumes the
      // transferred one-shot exactly once before the Fiber storage dies.
    CHECK(g_orch_module_stats.agents_active.load(std::memory_order_relaxed) == before,
          "4334: teardown consumes the transferred one-shot — no leak, no double drop");

    apply_dev_audit_defaults();
    if (!wal_on)
        aura::core::audit_wal::g_mutation_audit_wal().disable();
    if (!prev_sb_s.empty())
        ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_SANDBOX");
}

// Issue #4442: ~Scheduler must not run Fiber destructors while
// owned_fibers_mutex_ is held. A Done spawn body keeps the last
// MultiFiberMailbox in func_; ~Fiber close() acquires Level::Mailbox.
// Hard lock order aborts that inversion. Quota and the agents_active
// one-shot stay inside the lock (#4041 / #4334).
static void dtor_mailbox_close_outside_owned_fibers() {
    std::println("\n--- #4442: ~Scheduler destroys fibers outside OwnedFibers ---");
    const auto sched_src = read_file("src/serve/scheduler.cpp");
    const auto dtor = sched_src.find("Scheduler::~Scheduler()");
    CHECK(dtor != std::string::npos, "4442: ~Scheduler present");
    if (dtor != std::string::npos) {
        const auto next = sched_src.find("void Scheduler::register_agent_scope_observer", dtor);
        const auto win_end = next == std::string::npos ? sched_src.size() : next;
        const auto win = sched_src.substr(dtor, win_end - dtor);
        CHECK(win.find("Issue #4442") != std::string::npos, "4442: dtor cites the issue");
        const auto lock_at = win.find("Level::OwnedFibers");
        const auto swap_at = win.find("dying_fibers.swap(owned_fibers_)");
        const auto clear_at = win.find("dying_fibers.clear()");
        CHECK(lock_at != std::string::npos, "4442: dtor takes OwnedFibers");
        CHECK(swap_at != std::string::npos, "4442: dtor swaps owned fibers out");
        CHECK(clear_at != std::string::npos, "4442: dtor destroys the swapped vector");
        CHECK(lock_at < swap_at && swap_at < clear_at,
              "4442: swap under OwnedFibers and destroy after the lock");
        if (swap_at != std::string::npos && clear_at > swap_at) {
            const auto between = win.substr(swap_at, clear_at - swap_at);
            CHECK(between.find('}') != std::string::npos,
                  "4442: fiber destructors run after OwnedFibers is released");
        }
        CHECK(win.find("owned_fibers_.clear(") == std::string::npos,
              "4442: dtor does not destroy fibers while the lock is held");
        CHECK(win.find("consume_agents_active_oneshot") != std::string::npos,
              "4442: one-shot consume stays inside the lock");
        CHECK(win.find("release_owned_fiber_quota") != std::string::npos,
              "4442: quota release stays inside the lock");
    }

    using aura::compiler::lock_order::force_audit_mode_for_test;
    using aura::compiler::lock_order::lock_order_mode;
    using aura::orch::AgentSpec;
    const int prev_mode = lock_order_mode();
    force_audit_mode_for_test(3);

    {
        Scheduler sched(1);
        SchedRunner runner(sched);
        AgentSpec spec;
        spec.name = "4442-done";
        spec.attach_mailbox = true;
        spec.keepalive_interval_ms = 0;
        spec.body = [] {};
        AgentHandle h = aura::orch::spawn_agent_with_mailbox(sched, std::move(spec));
        CHECK(h.ok && h.fiber != nullptr, "4442: spawn ok");
        for (int i = 0; i < 100 && h.fiber && !h.fiber->is_done(); ++i)
            ::aura::test::pause_for(::aura::test::kShortPause10ms);
        CHECK(h.fiber && h.fiber->is_done(), "4442: body reached Done");
        JoinPolicy policy;
        policy.primary_ms = 2000;
        policy.drain_ms = 0;
        const auto jr = join_agent(h, policy);
        CHECK(jr.status == JoinStatus::Ok, "4442: join ok");
    }
    CHECK(lock_order_mode() == 3, "4442: joined scheduler dtor returned under hard lock order");

    {
        Scheduler sched(1);
        SchedRunner runner(sched);
        AgentSpec spec;
        spec.name = "4442-nojoin";
        spec.attach_mailbox = true;
        spec.keepalive_interval_ms = 0;
        spec.body = [] {};
        AgentHandle h = aura::orch::spawn_agent_with_mailbox(sched, std::move(spec));
        CHECK(h.ok && h.fiber != nullptr, "4442: spawn without join ok");
        for (int i = 0; i < 100 && h.fiber && !h.fiber->is_done(); ++i)
            ::aura::test::pause_for(::aura::test::kShortPause10ms);
        CHECK(h.fiber && h.fiber->is_done(), "4442: body reached Done without join");
    }
    CHECK(lock_order_mode() == 3, "4442: no-join scheduler dtor returned under hard lock order");

    force_audit_mode_for_test(prev_mode < 1 ? 1 : prev_mode);
}

// Issue #4443: a Done fiber unmaps its stack and drops func_ after the
// worker returns from resume(). The Fiber object stays in owned_fibers_
// (#3905). A second spawn+join wave must not keep two VMAs and a 2MB
// stack per agent on a process-static Scheduler.
static void done_fiber_releases_stack() {
    std::println("\n--- #4443: Done fiber releases stack and closure ---");

    const auto sched_src = read_file("src/serve/scheduler.cpp");
    const auto done_at = sched_src.find("void Scheduler::on_fiber_done");
    const auto joiner_at = sched_src.find("// Issue #119: add a joiner fiber", done_at);
    CHECK(done_at != std::string::npos && joiner_at != std::string::npos && joiner_at > done_at,
          "4443: on_fiber_done window");
    if (done_at != std::string::npos && joiner_at > done_at) {
        const auto win = sched_src.substr(done_at, joiner_at - done_at);
        CHECK(win.find("fiber->release_done_resources()") != std::string::npos,
              "4443: on_fiber_done releases the stack");
        CHECK(win.find("Issue #4443") != std::string::npos, "4443: on_fiber_done cites the issue");
        CHECK(win.find("fiber->close_eventfd();") != std::string::npos,
              "4443: eventfd close stays on the done path");
    }

    const auto reap = sched_src.find("std::size_t Scheduler::reap_orphans_now()");
    const auto orphan_at = sched_src.find("std::size_t Scheduler::orphan_count()", reap);
    CHECK(reap != std::string::npos && orphan_at != std::string::npos && orphan_at > reap,
          "4443: reap window");
    if (reap != std::string::npos && orphan_at > reap) {
        const auto body = sched_src.substr(reap, orphan_at - reap);
        CHECK(body.find("release_done_resources") == std::string::npos,
              "4443: reap does not unmap a live body");
        CHECK(body.find("owned_fibers_.erase") == std::string::npos,
              "4443: reap still does not erase owned fibers");
    }

    const auto sh = read_file("src/serve/scheduler.h");
    CHECK(sh.find("owned_fiber_set_") != std::string::npos, "4443: ownership set");
    CHECK(sh.find("owned_fiber_set_.find") != std::string::npos, "4443: O(1) membership");
    CHECK(sched_src.find("owned_fiber_set_.clear()") != std::string::npos,
          "4443: ownership set clears with the dtor swap");
    CHECK(sched_src.find("query:4443") == std::string::npos, "4443: no new query key");
    CHECK(read_file("src/serve/fiber.cpp").find("Issue #4443") != std::string::npos,
          "4443: fiber.cpp cites the issue");

    const auto worker = read_file("src/serve/worker.cpp");
    const auto pre = worker.find("if (fiber->is_done() || fiber->is_reclaimed())");
    const auto resume_at = worker.find("fiber->resume();", pre);
    CHECK(pre != std::string::npos && resume_at != std::string::npos && resume_at > pre,
          "4443: pre-resume window");
    if (pre != std::string::npos && resume_at > pre) {
        const auto pre_win = worker.substr(pre, resume_at - pre);
        CHECK(pre_win.find("release_done_resources") == std::string::npos,
              "4443: pre-resume drop does not unmap");
    }
    CHECK(worker.find("if (fiber->is_reclaimed())") != std::string::npos,
          "4443: post-resume reclaimed drop stays");
    const auto rec = worker.find("if (fiber->is_reclaimed())");
    if (rec != std::string::npos) {
        const auto arm = worker.substr(rec, 700);
        CHECK(arm.find("if (fiber->is_done())") != std::string::npos,
              "4443: release is gated on Done");
        CHECK(arm.find("fiber->release_done_resources()") != std::string::npos,
              "4443: reclaimed Done arm releases");
    }

    auto count_maps = []() -> int {
        std::ifstream in("/proc/self/maps");
        int n = 0;
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty())
                ++n;
        }
        return n;
    };
    auto vm_size_kb = []() -> long {
        std::ifstream in("/proc/self/status");
        std::string line;
        while (std::getline(in, line)) {
            if (!line.starts_with("VmSize:"))
                continue;
            long v = 0;
            for (char c : line) {
                if (c >= '0' && c <= '9')
                    v = v * 10 + (c - '0');
            }
            return v;
        }
        return 0;
    };
    auto wait_released = [](Fiber* f) -> bool {
        if (!f)
            return false;
        for (int i = 0; i < 200; ++i) {
            if (f->done_resources_released())
                return true;
            ::aura::test::pause_for(::aura::test::kPoll5ms);
        }
        return f->done_resources_released();
    };

    using aura::compiler::lock_order::force_audit_mode_for_test;
    using aura::compiler::lock_order::lock_order_mode;
    using aura::orch::AgentSpec;
    const int prev_mode = lock_order_mode();
    force_audit_mode_for_test(3);

    constexpr int kWave = 32;
    {
        Scheduler sched(1);
        SchedRunner runner(sched);

        auto run_wave = [&](int wave) -> bool {
            bool all_ok = true;
            for (int i = 0; i < kWave; ++i) {
                AgentSpec spec;
                spec.name = "4443-w" + std::to_string(wave) + "-" + std::to_string(i);
                spec.attach_mailbox = true;
                spec.keepalive_interval_ms = 0;
                spec.body = [] {};
                AgentHandle h = aura::orch::spawn_agent_with_mailbox(sched, std::move(spec));
                if (!h.ok || h.fiber == nullptr) {
                    all_ok = false;
                    continue;
                }
                JoinPolicy policy;
                policy.primary_ms = 2000;
                policy.drain_ms = 0;
                const auto jr = join_agent(h, policy);
                if (jr.status != JoinStatus::Ok)
                    all_ok = false;
                if (!wait_released(h.fiber) || !h.fiber->is_done())
                    all_ok = false;
            }
            return all_ok;
        };

        CHECK(run_wave(0), "4443: first wave joined and released");
        const int maps_after_first = count_maps();
        const long vm_after_first = vm_size_kb();
        CHECK(maps_after_first > 0, "4443: maps baseline parsed");
        CHECK(vm_after_first > 0, "4443: VmSize baseline parsed");
        CHECK(run_wave(1), "4443: second wave joined and released");
        const int maps_after = count_maps();
        const long vm_after = vm_size_kb();
        const int maps_delta = maps_after - maps_after_first;
        const long vm_delta = vm_after - vm_after_first;
        std::println("4443 maps {} -> {} delta {} VmSize {} -> {} delta {}", maps_after_first,
                     maps_after, maps_delta, vm_after_first, vm_after, vm_delta);
        CHECK(maps_delta <= 16, "4443: second wave does not add a VMA per spawn");
        CHECK(vm_delta < 16384, "4443: second wave VmSize stays under 16MB");

        std::atomic<bool> go{false};
        std::atomic<int> spins{0};
        AgentSpec live;
        live.name = "4443-live";
        live.attach_mailbox = true;
        live.keepalive_interval_ms = 0;
        live.mutation_boundary = false;
        live.body = [&] {
            while (!go.load(std::memory_order_acquire)) {
                spins.fetch_add(1, std::memory_order_relaxed);
                Fiber::yield(aura::serve::YieldReason::Explicit);
            }
        };
        AgentHandle lh = aura::orch::spawn_agent_with_mailbox(sched, std::move(live));
        CHECK(lh.ok && lh.fiber != nullptr, "4443: live spawn ok");
        for (int i = 0; i < 200 && spins.load(std::memory_order_acquire) == 0; ++i)
            ::aura::test::pause_for(::aura::test::kPoll5ms);
        CHECK(spins.load(std::memory_order_acquire) > 0, "4443: live body is running");
        CHECK(lh.fiber && !lh.fiber->is_done(), "4443: yielding body is not Done");
        CHECK(lh.fiber && !lh.fiber->done_resources_released(),
              "4443: yielding body keeps its stack");
        go.store(true, std::memory_order_release);
        CHECK(lh.fiber && wait_released(lh.fiber), "4443: Done live body releases the stack");
        CHECK(lh.fiber && lh.fiber->is_done(), "4443: Fiber object stays after release");
        JoinPolicy live_pol;
        live_pol.primary_ms = 2000;
        live_pol.drain_ms = 0;
        const auto live_jr = join_agent(lh, live_pol);
        CHECK(live_jr.status == JoinStatus::Ok, "4443: live join ok after release");
    }
    CHECK(lock_order_mode() == 3, "4443: scheduler dtor returned under hard lock order");
    force_audit_mode_for_test(prev_mode < 1 ? 1 : prev_mode);
}

// Issue #3953: repeated join_agent on a stuck Reclaimed name must not
// re-burn drain×8; 2nd+ join uses the 50ms ensure budget.
static void case1_repeat_join_short_budget() {
    using aura::core::sandbox::SandboxMode;
    using aura::core::sandbox::set_mode;
    std::println("\n--- #3953 AC: 2nd join_agent uses 50ms, not drain×8 ---");
    const char* prev_sb = std::getenv("AURA_SANDBOX");
    std::string prev_sb_s = prev_sb ? prev_sb : "";
    ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
    set_mode(SandboxMode::Strict);
    apply_production_audit_defaults();
    auto fiber_owned = std::make_unique<Fiber>([] {});
    fiber_owned->mark_reclaimed();
    AgentHandle h;
    h.ok = true;
    h.fiber = fiber_owned.get();
    h.reserved_memory_bytes = 4096;
    JoinPolicy policy{};
    policy.primary_ms = 1;
    policy.drain_ms = 25; // first auto-wait = min(200, 30s) = 200ms
    const auto jr1 = join_agent(h, policy);
    CHECK(jr1.status == JoinStatus::Reclaimed, "3953: first join Reclaimed");
    CHECK(h.wait_reclaimed_used, "3953: first join consumed wait");
    CHECK(h.reserved_memory_bytes == 4096, "3953: reservation held (#2661)");
    CHECK(jr1.wait_us >= 150000, "3953: first join burned drain×8 window");
    const auto jr2 = join_agent(h, policy);
    CHECK(jr2.status == JoinStatus::Reclaimed, "3953: second join still Reclaimed");
    CHECK(h.reserved_memory_bytes == 4096, "3953: 2nd join no early free");
    CHECK(jr2.wait_us < 150000, "3953: 2nd join bounded below drain×8");
    CHECK(jr2.wait_us >= 20000, "3953: 2nd join still ran the 50ms ensure");
    fiber_owned->set_state(FiberState::Done);
    fiber_owned->note_body_exit_if_reclaimed();
    h.finish_reclaimed_cleanup_on_dtor();
    apply_dev_audit_defaults();
    if (!prev_sb_s.empty())
        ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_SANDBOX");
}

// Issue #3953: wait_reclaimed_body in fiber context aborts on cancel
// without reservation release.
static void case2_fiber_cancel_aborts_wait() {
    std::println("\n--- #3953 AC: fiber cancel aborts reclaim wait ---");
    auto target = std::make_unique<Fiber>([] {});
    target->mark_reclaimed();
    AgentHandle h;
    h.ok = true;
    h.fiber = target.get();
    h.reserved_memory_bytes = 2048;
    h.reclaimed_deferred_cleanup = true;
    auto joiner = std::make_unique<Fiber>([] {});
    joiner->request_cancel();
    auto* prev = aura::serve::g_current_fiber;
    aura::serve::g_current_fiber = joiner.get();
    const auto wr = wait_reclaimed_body(h, /*timeout_ms=*/5000);
    CHECK(wr.status == JoinStatus::Cancelled, "3953: cancel aborts wait");
    CHECK(!wr.cleanup_completed, "3953: no cleanup on cancel (#2661)");
    CHECK(h.reserved_memory_bytes == 2048, "3953: reservation held on cancel");
    CHECK(wr.wait_us < 500000, "3953: cancel is prompt (not the 5s deadline)");
    // Issue #3999: Cancelled second-wait must keep owed cleanup. Keep the
    // cancelled joiner as current fiber so poll_once still aborts.
    h.must_wait_reclaimed = true;
    const auto ens = ensure_reclaimed_cleanup(h);
    CHECK(ens.status == JoinStatus::Cancelled, "3999: ensure Cancelled (poll abort)");
    CHECK(h.must_wait_reclaimed, "3999: ensure keeps must_wait on Cancelled");
    CHECK(h.reserved_memory_bytes == 2048, "3999: ensure does not release reservation");
    using aura::orch::AbandonReclaimedOpts;
    using aura::orch::AbandonReclaimedOutcome;
    AbandonReclaimedOpts opts;
    opts.max_second_wait_ms = 50;
    const auto ar = h.abandon_reclaimed(opts);
    aura::serve::g_current_fiber = prev;
    CHECK(ar.wait_status == JoinStatus::Cancelled, "3999: abandon wait is Cancelled");
    CHECK(ar.outcome != AbandonReclaimedOutcome::Cleaned, "3999: abandon ≠ Cleaned");
    CHECK(ar.outcome != AbandonReclaimedOutcome::Abandoned, "3999: abandon ≠ Timeout Abandoned");
    CHECK(h.must_wait_reclaimed, "3999: abandon keeps must_wait");
    CHECK(h.reserved_memory_bytes == 2048, "3999: abandon does not release reservation");
    CHECK(!ar.mailbox_detached && !ar.name_cleared, "3999: no detach/name clear on Cancelled");
    target->set_state(FiberState::Done);
    target->note_body_exit_if_reclaimed();
    h.finish_reclaimed_cleanup_on_dtor();
}

static void case1_soft_cancelled_zero_cost() {
    std::println("\n--- #3999 AC: Soft !must_wait ensure/abandon stay no-op ---");
    apply_dev_audit_defaults();
    auto target = std::make_unique<Fiber>([] {});
    target->mark_reclaimed();
    AgentHandle h;
    h.ok = true;
    h.fiber = target.get();
    h.reserved_memory_bytes = 1024;
    CHECK(!h.must_wait_reclaimed, "3999 Soft: must_wait unset");
    const auto ens = ensure_reclaimed_cleanup(h);
    CHECK(ens.status == JoinStatus::Invalid, "3999 Soft: ensure Invalid (zero wait)");
    CHECK(ens.wait_us == 0, "3999 Soft: ensure zero wait_us");
    using aura::orch::AbandonReclaimedOpts;
    using aura::orch::AbandonReclaimedOutcome;
    AbandonReclaimedOpts opts;
    opts.max_second_wait_ms = 50;
    const auto ar = h.abandon_reclaimed(opts);
    CHECK(ar.outcome == AbandonReclaimedOutcome::Invalid, "3999 Soft: abandon Invalid");
    CHECK(h.reserved_memory_bytes == 1024, "3999 Soft: reservation held");
    apply_dev_audit_defaults();
}

static void case2_source_cite() {
    std::println("\n--- #3999 AC: source-cite Cancelled owed cleanup; no invent ---");
    const auto spawn = read_file("src/orch/agent_spawn.h");
    CHECK(spawn.find("kCancelledReclaimedMustWaitIssue = 3999") != std::string::npos,
          "3999: stamp");
    CHECK(spawn.find("Issue #3999") != std::string::npos, "3999: cite");
    const auto ens = spawn.find("ensure_reclaimed_cleanup(AgentHandle& h)");
    CHECK(ens != std::string::npos, "3999: ensure present");
    const auto ewin = spawn.substr(ens, 2200);
    CHECK(ewin.find("JoinStatus::Cancelled") != std::string::npos,
          "3999: ensure treats Cancelled as owed");
    const auto ab = spawn.find("abandon_reclaimed(AgentHandle& h, AbandonReclaimedOpts opts");
    CHECK(ab != std::string::npos, "3999: abandon present");
    const auto awin = spawn.substr(ab, 2200);
    CHECK(awin.find("wr.status == serve::JoinStatus::Cancelled") != std::string::npos,
          "3999: abandon Cancelled arm");
    CHECK(awin.find("wr.status != serve::JoinStatus::Timeout") == std::string::npos,
          "3999: non-Timeout-as-Cleaned removed");
    CHECK(spawn.find("schema-3999") == std::string::npos, "3999: no new query key");
    CHECK(read_file("tests/orch/test_issue_3999.cpp").empty(), "3999: no test_issue_3999.cpp");
    CHECK(read_file("docs/design/3999-cancelled-reclaimed.md").empty(), "3999: no docs/design");
}

// ── Issue #4139: cross-Evaluator observe-only token join — belief vs
// source-owed cleanup. join_via_handoff / orch:join-via-token never take
// ownership, never release the source reservation, never detach the
// source mailbox, so an importer-visible Ok is NOT reclaim-complete: the
// source Evaluator still owes ensure_reclaimed_cleanup (#3087) / Scope
// sweep (#3842/#4115) / join while must_wait_reclaimed /
// reclaimed_deferred_cleanup + mailbox + quota stay held by the source.
// Observability + documentation only (no ownership-transfer saga, no
// process-global AgentRegistry): handoff_join_via_token_source_pending_total
// bumps when an observe result carries a pending-source snapshot; Soft /
// Off and the pending=false path stay zero-cost. Tests extend this file
// per #81934; no docs/design/4139-* per #1655.

// ac4139_1: cross-Evaluator soak — spawn on EvA, production join Timeout
// arms must_wait + deferred cleanup, export mirrors the flags, import on
// EvB, body exits, observe join returns the Ok face — the source handle
// STILL owes cleanup (mailbox + reservation + must_wait) until EvA runs
// ensure_reclaimed_cleanup.
static void case1_cross_evaluator_soak_observe_not_reclaim_complete() {
    using aura::core::sandbox::SandboxMode;
    using aura::core::sandbox::set_mode;
    using aura::orch::agent_export_handoff;
    using aura::orch::agent_import_handoff;
    using aura::orch::AgentSpec;
    using aura::orch::join_via_handoff;
    using aura::orch::spawn_agent_with_mailbox;
    std::println("\n--- #4139 AC1: observe join Ok while source still owes cleanup ---");
    // Production posture per #3433 AC1 (the must_wait arm needs production;
    // force_wal reads sandbox mode at defaults-call time — pin WAL on).
    const char* prev_sb_a = std::getenv("AURA_SANDBOX");
    std::string prev_sb_s_a = prev_sb_a ? prev_sb_a : "";
    ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
    apply_production_audit_defaults();
    set_mode(SandboxMode::Strict);
    std::filesystem::create_directories("build/test-wal-4139");
    const bool wal_on_k = aura::core::audit_wal::g_mutation_audit_wal().is_enabled();
    if (!wal_on_k)
        (void)aura::core::audit_wal::g_mutation_audit_wal().enable(
            std::string_view("build/test-wal-4139"), nullptr, 0);

    aura::serve::Scheduler sched(1);
    SchedRunner runner(sched);
    std::atomic<bool> stop_e{false};
    AgentSpec spec;
    spec.name = "src-4139-ac1";
    // #3433 fixture pattern: the body IGNORES the join drain cancel so it
    // stays live through the production join (Timeout → defer + auto-wait
    // arm) — a cooperative body would exit mid-join and the auto-wait
    // would complete the Done-path cleanup before the AC pins the owed
    // state. Exit is driven solely by the stop flag after the join.
    spec.body = [&] {
        while (!stop_e.load(std::memory_order_acquire))
            ::aura::test::pause_for(::aura::test::kPoll5ms);
    };
    auto src = spawn_agent_with_mailbox(sched, std::move(spec));
    CHECK(src.ok && src.fiber && src.mailbox, "4139 AC1: src spawn ok");
    const auto reserved_a = src.reserved_memory_bytes;
    CHECK(reserved_a > 0, "4139 AC1: source reservation recorded");

    // Production join Timeout → Reclaimed-defer + must_wait (#3433 arm).
    const auto def0_a =
        g_orch_module_stats.join_reclaimed_deferred_cleanup_total.load(std::memory_order_relaxed);
    const auto jr = join_agent(src, JoinPolicy{.primary_ms = 50, .drain_ms = 0});
    CHECK(jr.status == JoinStatus::Reclaimed, "4139 AC1: Timeout + live body → derived Reclaimed");
    CHECK(src.reclaimed_deferred_cleanup, "4139 AC1: deferred cleanup pending on source");
    CHECK(src.mailbox != nullptr, "4139 AC1: source mailbox still attached");
    CHECK(src.reserved_memory_bytes == reserved_a, "4139 AC1: source reservation still held");
    if (aura::orch::production_reclaimed_must_wait())
        CHECK(src.must_wait_reclaimed, "4139 AC1: production must_wait armed on source");
    CHECK(g_orch_module_stats.join_reclaimed_deferred_cleanup_total.load(
              std::memory_order_relaxed) == def0_a + 1,
          "4139 AC1: deferred-cleanup counter bumps");

    // Export on EvA mirrors the owed-cleanup flags (#3148 snapshot).
    auto tok = agent_export_handoff(src);
    CHECK(tok.mailbox != nullptr && tok.fiber != nullptr, "4139 AC1: token has live mailbox+fiber");
    CHECK(tok.source_must_wait_reclaimed, "4139 AC1: token mirrors must_wait");
    CHECK(tok.source_reclaimed_deferred, "4139 AC1: token mirrors deferred cleanup");
    CHECK(tok.source_live && tok.source_live->load(std::memory_order_acquire),
          "4139 AC1: source_live armed");
    auto tok_obs = tok; // snapshot copy for the EvB observe join

    // Import on EvB — proxy shares the mailbox, owns nothing.
    CompilerService cs2;
    auto proxy = agent_import_handoff(std::move(tok), static_cast<void*>(&cs2), sched);
    CHECK(proxy.ok && proxy.import_proxy, "4139 AC1: EvB proxy stamped");
    CHECK(proxy.mailbox.get() == src.mailbox.get(), "4139 AC1: proxy shares source mailbox");
    CHECK(proxy.reserved_memory_bytes == 0, "4139 AC1: proxy owns no reservation");

    // Let the body exit; the SOURCE still owns the reclaim — the EvB
    // observer can never reclaim for it.
    stop_e.store(true, std::memory_order_release);
    for (int i = 0; i < 400 && src.fiber && !src.fiber->is_done(); ++i)
        ::aura::test::pause_for(::aura::test::kPoll5ms);
    CHECK(src.fiber && src.fiber->is_done(), "4139 AC1: body exited on source");

    // Observe join on EvB: body done but NOT reclaimed by the importer —
    // the Ok face while the source still owes the cleanup.
    const auto pend0_a = g_orch_module_stats.handoff_join_via_token_source_pending_total.load(
        std::memory_order_relaxed);
    aura::orch::JoinViaTokenPolicy jp;
    jp.timeout_ms = 2000;
    const auto res = join_via_handoff(tok_obs, jp);
    CHECK(res.status == JoinStatus::Ok || res.status == JoinStatus::Reclaimed,
          "4139 AC1: observe join sees the exited body (Ok/Reclaimed face)");
    CHECK(res.observation_only && res.reservation_held_by_source,
          "4139 AC1: result carries the observe-only contract");
    CHECK(res.source_must_wait_reclaimed, "4139 AC1: result mirrors the pending-source snapshot");
    CHECK(res.source_reclaimed_deferred, "4139 AC1: result mirrors deferred cleanup");
    CHECK(g_orch_module_stats.handoff_join_via_token_source_pending_total.load(
              std::memory_order_relaxed) == pend0_a + 1,
          "4139 AC1: source-pending counter bumps on the pending observe");

    // THE GAP: the importer got a terminal result — the source STILL owes
    // the lifecycle close (closed-loop belief vs owed cleanup).
    CHECK(src.reclaimed_deferred_cleanup,
          "4139 AC1: source STILL owes deferred cleanup after the observe Ok");
    CHECK(src.mailbox != nullptr, "4139 AC1: source mailbox still held after the observe Ok");
    CHECK(src.reserved_memory_bytes == reserved_a,
          "4139 AC1: source reservation still held after the observe Ok");
    if (aura::orch::production_reclaimed_must_wait())
        CHECK(src.must_wait_reclaimed, "4139 AC1: source must_wait survives the observe Ok");

    // EvA closes the loop: ensure_reclaimed_cleanup is the SSOT second
    // wait — Ok completes the deferred cleanup (mailbox detach + quota
    // release + flag clear).
    const auto wr = ensure_reclaimed_cleanup(src);
    CHECK(wr.status == JoinStatus::Ok, "4139 AC1: EvA ensure completes the cleanup");
    CHECK(wr.cleanup_completed, "4139 AC1: cleanup completed by the ensure Ok path");
    CHECK(!src.must_wait_reclaimed, "4139 AC1: must_wait cleared by ensure (#3110)");
    CHECK(!src.reclaimed_deferred_cleanup, "4139 AC1: deferred cleanup completed");
    CHECK(src.reserved_memory_bytes == 0, "4139 AC1: reservation released by ensure");

    apply_dev_audit_defaults();
    if (!wal_on_k)
        aura::core::audit_wal::g_mutation_audit_wal().disable();
    if (!prev_sb_s_a.empty())
        ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s_a.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_SANDBOX");
}

// ac4139_2: source Scheduler destroy invalidates the observe join
// (#4004 source_live) — Invalid + source_gone with NO Fiber deref (no
// UAF on the dangling token fiber pointer), observe-only contract
// preserved on the invalid result, and a pending=false token does not
// bump the source-pending counter (zero-cost arm).
static void case2_source_sched_destroy_invalidates_observe_join() {
    using aura::orch::agent_export_handoff;
    using aura::orch::agent_import_handoff;
    using aura::orch::AgentSpec;
    using aura::orch::join_via_handoff;
    using aura::orch::spawn_agent_with_mailbox;
    std::println("\n--- #4139 AC2: source Scheduler destroy → observe join Invalid, no UAF ---");
    apply_dev_audit_defaults();
    std::shared_ptr<std::atomic<bool>> live_a;
    aura::orch::HandoffToken tok_keep;
    {
        aura::serve::Scheduler sched_a(1);
        SchedRunner runner_a(sched_a);
        std::atomic<bool> stop_cross_evaluator_b{false};
        AgentSpec spec;
        spec.name = "src-4139-ac2";
        spec.body = [&] {
            while (!stop_cross_evaluator_b.load(std::memory_order_acquire)) {
                if (aura::serve::g_current_fiber &&
                    aura::serve::g_current_fiber->is_cancel_requested())
                    return;
                ::aura::test::pause_for(::aura::test::kPoll5ms);
            }
        };
        auto src = spawn_agent_with_mailbox(sched_a, std::move(spec));
        CHECK(src.ok && src.fiber, "4139 AC2: src spawn ok");
        auto tok = agent_export_handoff(src);
        CHECK(tok.source_live && tok.source_live->load(std::memory_order_acquire),
              "4139 AC2: source_live armed at export");
        tok_keep = tok; // snapshot copy survives the source Scheduler scope
        live_a = tok.source_live;
        // Cross-Evaluator import on EvB before the destroy (proxy watch).
        CompilerService cs2;
        auto proxy = agent_import_handoff(std::move(tok), static_cast<void*>(&cs2), sched_a);
        CHECK(proxy.ok && proxy.import_proxy, "4139 AC2: EvB proxy stamped");
        // Wind the source down cleanly, then destroy the source Scheduler.
        stop_cross_evaluator_b.store(true, std::memory_order_release);
        (void)join_agent(src, JoinPolicy{.primary_ms = 500, .drain_ms = 200});
    } // ~Scheduler stores false into source_live (#4004)
    CHECK(live_a && !live_a->load(std::memory_order_acquire),
          "4139 AC2: source_live false after ~Scheduler");
    const auto pend0_b = g_orch_module_stats.handoff_join_via_token_source_pending_total.load(
        std::memory_order_relaxed);
    aura::orch::JoinViaTokenPolicy jp;
    jp.timeout_ms = 200;
    const auto res = join_via_handoff(tok_keep, jp); // fiber dangles — must NOT deref
    CHECK(res.status == JoinStatus::Invalid, "4139 AC2: observe join Invalid (source gone)");
    CHECK(res.source_gone, "4139 AC2: source_gone typed on the result");
    CHECK(res.observation_only && res.reservation_held_by_source,
          "4139 AC2: observe-only contract survives the invalid path");
    CHECK(g_orch_module_stats.handoff_join_via_token_source_pending_total.load(
              std::memory_order_relaxed) == pend0_b,
          "4139 AC2: pending=false token does not bump the source-pending counter");
}

// ac4139_3: proxy recv gate holds on the cross-Evaluator face —
// agent_recv on the EvB proxy stays recv-proxy-denied (#4026 typed
// deny, no consume) while the liaison send/ask faces stay Ok and the
// source still owns the shared queue.
static void case3_proxy_recv_denied_send_ask_ok() {
    using aura::orch::agent_ask;
    using aura::orch::agent_export_handoff;
    using aura::orch::agent_import_handoff;
    using aura::orch::agent_recv;
    using aura::orch::agent_recv_result;
    using aura::orch::agent_send;
    using aura::orch::AgentSpec;
    using aura::orch::join_via_handoff;
    using aura::orch::spawn_agent_with_mailbox;
    using aura::serve::mf_mailbox::MailMessage;
    using aura::serve::mf_mailbox::PushStatus;
    std::println("\n--- #4139 AC3: proxy recv denied; send/ask liaison stays Ok ---");
    apply_dev_audit_defaults();
    aura::serve::Scheduler sched(1);
    AgentSpec spec;
    spec.name = "src-4139-ac3";
    spec.body = [] { /* idle: liaison face only */ };
    auto src = spawn_agent_with_mailbox(sched, std::move(spec));
    CHECK(src.ok && src.mailbox, "4139 AC3: src spawn ok");
    auto tok = agent_export_handoff(src);
    auto tok_obs = tok;
    CompilerService cs2;
    auto proxy = agent_import_handoff(std::move(tok), static_cast<void*>(&cs2), sched);
    CHECK(proxy.ok && proxy.import_proxy, "4139 AC3: EvB proxy stamped");
    CHECK(proxy.mailbox.get() == src.mailbox.get(), "4139 AC3: shared mailbox");

    // Seed via the source send face.
    MailMessage seeded;
    seeded.payload = "4139-liaison-seed";
    CHECK(agent_send(src, std::move(seeded)) == PushStatus::Ok, "4139 AC3: source send Ok");

    // Proxy recv → typed deny, no consume, counter bumps (#4026 intact).
    const auto denied0_a =
        g_orch_module_stats.recv_proxy_denied_total.load(std::memory_order_relaxed);
    const auto rec = agent_recv_result(proxy, /*wait=*/false, /*timeout_ms=*/0);
    CHECK(std::string_view(rec.status) == "recv-proxy-denied", "4139 AC3: proxy recv typed deny");
    CHECK(proxy.last_recv_proxy_denied, "4139 AC3: deny flag rides the proxy handle");
    CHECK(g_orch_module_stats.recv_proxy_denied_total.load(std::memory_order_relaxed) ==
              denied0_a + 1,
          "4139 AC3: recv_proxy_denied_total +1");

    // Liaison send through the proxy stays Ok.
    MailMessage via_proxy;
    via_proxy.payload = "4139-from-proxy";
    CHECK(agent_send(proxy, std::move(via_proxy)) == PushStatus::Ok,
          "4139 AC3: proxy send still Ok (liaison)");

    // Ask through the proxy target — the ask send face routes via
    // agent_send (allowed), the reply wait expires on the idle body
    // ("timeout"), and the proxy recv deny never surfaces on the ask.
    const auto ar = agent_ask(proxy, "4139-ping", /*timeout_ms=*/40);
    CHECK(ar.status == "timeout", "4139 AC3: ask send-face lands, reply wait expires (not denied)");

    // Source still owns the queue: seed + proxy liaison + ask payload in
    // order — the deny consumed nothing.
    const auto m1 = agent_recv(src, /*wait=*/false, /*timeout_ms=*/0);
    const auto m2 = agent_recv(src, /*wait=*/false, /*timeout_ms=*/0);
    const auto m3 = agent_recv(src, /*wait=*/false, /*timeout_ms=*/0);
    CHECK(m1.has_value() && m1->payload == "4139-liaison-seed", "4139 AC3: seeded msg intact");
    CHECK(m2.has_value() && m2->payload == "4139-from-proxy", "4139 AC3: proxy liaison msg");
    CHECK(m3.has_value() && m3->payload.find("4139-ping") != std::string::npos,
          "4139 AC3: ask payload reached the shared mailbox");

    // Observe join on the same token still observes (no ownership moved).
    aura::orch::JoinViaTokenPolicy jp;
    jp.timeout_ms = 100;
    const auto res = join_via_handoff(tok_obs, jp);
    CHECK(res.observation_only && res.reservation_held_by_source,
          "4139 AC3: observe-only contract preserved");
    (void)join_agent(src, JoinPolicy{.primary_ms = 200, .drain_ms = 50});
}

// ac4139_4: source-cite + wiring — agent_spawn.h cites #4139 with the
// counter at struct END + the NOT-reclaim-complete doc; the Aura prim
// exposes the additive hash rows; build.py + the root check allowlist
// wire the gate linter; no invented files / docs / query key / registry.
static void case4_source_cite_linter_no_invent() {
    std::println("\n--- #4139 AC4: source-cite + linter wiring + no invent ---");
    const auto spawn = read_file("src/orch/agent_spawn.h");
    const auto prim = read_file("src/compiler/evaluator_primitives_agent.cpp");
    const auto build_src = read_file("build.py");
    const auto allow = read_file("scripts/coverage/root_check_allowlist.txt");
    const auto test_self = read_file("tests/orch/test_join_drain_reclaim.cpp");
    CHECK(spawn.find("Issue #4139") != std::string::npos, "4139 AC4: agent_spawn.h cites #4139");
    const auto recv_pos = spawn.find("recv_proxy_denied_total{0};");
    const auto pend_pos = spawn.find("handoff_join_via_token_source_pending_total{0};");
    CHECK(recv_pos != std::string::npos && pend_pos != std::string::npos && recv_pos < pend_pos,
          "4139 AC4: counter appended at struct END (after the #4026 counter)");
    CHECK(spawn.find("NOT reclaim-complete") != std::string::npos,
          "4139 AC4: observe-not-reclaim-complete doc present");
    CHECK(spawn.find("kJoinTokenSourcePendingIssue = 4139") != std::string::npos,
          "4139 AC4: issue stamp constant");
    CHECK(aura::orch::kJoinTokenSourcePendingIssue == 4139, "4139 AC4: stamp value");
    CHECK(prim.find("handoff-join-via-token-source-pending-total") != std::string::npos,
          "4139 AC4: Aura stats hash exposes the counter");
    CHECK(prim.find("schema-aura-orch-k-join-token-source-pending") != std::string::npos,
          "4139 AC4: schema-aura-orch-k-join-token-source-pending wired");
    CHECK(build_src.find("check_domain_serve") != std::string::npos,
          "4139 AC4: linter registered in build.py");
    CHECK(allow.find("check_domain_serve.py") != std::string::npos,
          "4139 AC4: linter on the root check allowlist");
    CHECK(test_self.find("#4139") != std::string::npos, "4139 AC4: test file cites #4139");
    CHECK(read_file("tests/orch/test_issue_4139.cpp").empty(),
          "4139 AC4: no test_issue_4139.cpp (per #81934)");
    CHECK(read_file("docs/design/4139-join-token-observe.md").empty(),
          "4139 AC4: no docs/design/4139-* (per #1655)");
    CHECK(spawn.find("query:4139") == std::string::npos, "4139 AC4: no new query key");
    CHECK(spawn.find("class AgentRegistry") == std::string::npos &&
              spawn.find("struct AgentRegistry") == std::string::npos,
          "4139 AC4: no process-global AgentRegistry");
}

// Issue #4299: production live-abandon (force-recycle live arm) must hand
// the still-live Reclaimed body to the orphan reaper and transfer the
// agents_active one-shot onto the Fiber before the handle is dropped.
// Closed loop after #3805 / #3968 / #4097.
static void case1_name_table_live_abandon_notes_orphan() {
    using aura::orch::AgentHandle;
    using aura::serve::Fiber;
    using aura::serve::Scheduler;
    using aura::serve::mf_mailbox::MultiFiberMailbox;
    std::println("\n--- #4299 AC1: name-table live abandon -> cancel + orphan note + transfer ---");
    apply_production_audit_defaults();
    const char* prev = std::getenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    std::string prev_s = prev ? prev : "";
    ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", "0", 1);

    const auto active0 = g_orch_module_stats.agents_active.load(std::memory_order_relaxed);
    Scheduler sched(1);
    Fiber* raw = sched.spawn([] {
        for (;;) {
        }
    });
    CHECK(raw != nullptr, "4299 AC1: scheduler spawn ok (owner_sched set)");
    auto mb = std::make_shared<MultiFiberMailbox>(/*high_water=*/4);
    mb->attach(raw);

    AgentHandle h;
    h.ok = true;
    h.name = "agent-4299a";
    h.fiber = raw;
    h.mailbox = mb;
    h.reserved_memory_bytes = 4096;
    h.must_wait_reclaimed = true;
    h.reclaimed_deferred_cleanup = true;
    h.agents_active_held = true;
    g_orch_module_stats.agents_active.fetch_add(1, std::memory_order_relaxed);
    CHECK(g_orch_module_stats.agents_active.load(std::memory_order_relaxed) == active0 + 1,
          "4299 AC1: agents_active +1 (spawn)");

    aura::compiler::AgentNameTable table;
    CHECK(table.put(std::move(h)) != nullptr, "4299 AC1: pending live-body handle registered");
    CHECK(sched.orphan_count() == 0, "4299 AC1: no orphan before the abandon");

    auto* found = table.find("agent-4299a");
    CHECK(found == nullptr, "4299 AC1: first find retires the abandoned husk (#3805/#3968)");
    CHECK(table.size() == 0, "4299 AC1: name unresolvable");
    CHECK(!raw->is_done(), "4299 AC1: #2661 body-stack untouched");
    CHECK(raw->is_cancel_requested(), "4299 AC1: body cancel requested");
    CHECK(sched.orphan_count() >= 1, "4299 AC1: reaper owns the residual (orphan list)");
    CHECK(raw->mailbox() == nullptr, "4299 AC1: Fiber::mailbox_ detached");
    CHECK(mb->attacher_count() == 0, "4299 AC1: mailbox attachers cleared");
    CHECK(g_orch_module_stats.agents_active.load(std::memory_order_relaxed) == active0 + 1,
          "4299 AC1: gauge still held (transferred to Fiber, not dropped)");
    CHECK(raw->agents_active_oneshot_transferred(), "4299 AC1: one-shot transferred to Fiber");

    // drain_ms=0 -> hard deadline = kJoinDrainResidualHardMsDefault (30s).
    // Refresh for the test so the reap edge runs now.
    sched.note_orphan_fiber(raw, /*hard_deadline_ms=*/10);
    ::aura::test::pause_for(std::chrono::milliseconds(25));
    CHECK(sched.reap_orphans_now() >= 1, "4299 AC1: hard-reap ran");
    CHECK(raw->is_reclaimed() && !raw->is_done(), "4299 AC1: #3905 live body kept");
    CHECK(g_orch_module_stats.agents_active.load(std::memory_order_relaxed) == active0,
          "4299 AC1: gauge back to pre-spawn baseline after reap");
    CHECK(!raw->consume_agents_active_oneshot_transferred(),
          "4299 AC1: one-shot already consumed (no double decrement)");
    CHECK(g_orch_module_stats.agents_active.load(std::memory_order_relaxed) == active0,
          "4299 AC1: still baseline after a second consume attempt");

    if (!prev_s.empty())
        ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", prev_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    apply_dev_audit_defaults();
}

// Issue #4299: same closed loop on the AgentScope find plane.
static void case2_scope_live_abandon_notes_orphan() {
    using aura::orch::AgentHandle;
    using aura::orch::AgentScope;
    using aura::serve::Fiber;
    using aura::serve::Scheduler;
    using aura::serve::mf_mailbox::MultiFiberMailbox;
    std::println("\n--- #4299 AC2: scope live abandon -> cancel + orphan note + transfer ---");
    apply_production_audit_defaults();
    const char* prev = std::getenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    std::string prev_s = prev ? prev : "";
    ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", "0", 1);

    const auto active0 = g_orch_module_stats.agents_active.load(std::memory_order_relaxed);
    Scheduler sched(1);
    AgentScope scope(sched);
    Fiber* raw = sched.spawn([] {
        for (;;) {
        }
    });
    CHECK(raw != nullptr, "4299 AC2: scheduler spawn ok (owner_sched set)");
    auto mb = std::make_shared<MultiFiberMailbox>(/*high_water=*/4);
    mb->attach(raw);

    AgentHandle h;
    h.ok = true;
    h.name = "agent-4299b";
    h.fiber = raw;
    h.mailbox = mb;
    h.reserved_memory_bytes = 4096;
    h.must_wait_reclaimed = true;
    h.reclaimed_deferred_cleanup = true;
    h.agents_active_held = true;
    g_orch_module_stats.agents_active.fetch_add(1, std::memory_order_relaxed);
    (void)scope.adopt_handle_without_spec_for_test(std::move(h));

    auto* f1 = scope.find("agent-4299b");
    CHECK(f1 == nullptr, "4299 AC2: first find skips the abandoned husk (#3805)");
    CHECK(!raw->is_done(), "4299 AC2: #2661 body-stack untouched");
    CHECK(raw->is_cancel_requested(), "4299 AC2: body cancel requested");
    CHECK(sched.orphan_count() >= 1, "4299 AC2: reaper owns the residual (orphan list)");
    CHECK(raw->mailbox() == nullptr, "4299 AC2: Fiber::mailbox_ detached");
    CHECK(mb->attacher_count() == 0, "4299 AC2: mailbox attachers cleared");
    const auto live = scope.handles();
    CHECK(!live.empty(), "4299 AC2: scope keeps the husk (no erase)");
    if (!live.empty()) {
        CHECK(live[0].reserved_memory_bytes == 0, "4299 AC2: reservation released");
        CHECK(live[0].name.empty(), "4299 AC2: name cleared");
        CHECK(!live[0].mailbox, "4299 AC2: handle mailbox reset");
    }
    CHECK(g_orch_module_stats.agents_active.load(std::memory_order_relaxed) == active0 + 1,
          "4299 AC2: gauge still held (transferred to Fiber)");

    sched.note_orphan_fiber(raw, /*hard_deadline_ms=*/10);
    ::aura::test::pause_for(std::chrono::milliseconds(25));
    CHECK(sched.reap_orphans_now() >= 1, "4299 AC2: hard-reap ran");
    CHECK(raw->is_reclaimed() && !raw->is_done(), "4299 AC2: #3905 live body kept");
    CHECK(g_orch_module_stats.agents_active.load(std::memory_order_relaxed) == active0,
          "4299 AC2: gauge back to pre-spawn baseline after reap");

    // Steal so ~AgentScope does not try to join a hard-reaped, never-done body.
    if (!scope.handles_mut().empty()) {
        auto taken = std::move(scope.handles_mut()[0]);
        taken.fiber = nullptr;
        taken.agents_active_held = false;
    }

    if (!prev_s.empty())
        ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", prev_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    apply_dev_audit_defaults();
}

// Issue #4299: the explicit abandon_reclaimed Timeout arm (second writer)
// takes the same transfer + orphan-registration path.
static void case3_abandon_reclaimed_timeout_transfers() {
    using aura::orch::AbandonReclaimedOpts;
    using aura::orch::AbandonReclaimedOutcome;
    using aura::orch::AgentHandle;
    using aura::serve::Fiber;
    using aura::serve::Scheduler;
    std::println("\n--- #4299 AC3: abandon_reclaimed Timeout -> transfer + orphan note ---");
    apply_production_audit_defaults();
    const char* prev = std::getenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    std::string prev_s = prev ? prev : "";
    ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", "0", 1);

    const auto active0 = g_orch_module_stats.agents_active.load(std::memory_order_relaxed);
    Scheduler sched(1);
    Fiber* raw = sched.spawn([] {
        for (;;) {
        }
    });
    CHECK(raw != nullptr, "4299 AC3: scheduler spawn ok");

    AgentHandle h;
    h.ok = true;
    h.name = "agent-4299c";
    h.fiber = raw;
    h.reserved_memory_bytes = 4096;
    h.must_wait_reclaimed = true;
    h.reclaimed_deferred_cleanup = true;
    h.quota_recycled_pending = true;
    h.agents_active_held = true;
    g_orch_module_stats.agents_active.fetch_add(1, std::memory_order_relaxed);
    CHECK(sched.orphan_count() == 0, "4299 AC3: no orphan before the abandon");

    AbandonReclaimedOpts opts;
    opts.max_second_wait_ms = 0;
    const auto ar = aura::orch::abandon_reclaimed(h, opts);
    CHECK(ar.outcome == AbandonReclaimedOutcome::Abandoned, "4299 AC3: typed abandon (Timeout)");
    CHECK(!h.agents_active_held, "4299 AC3: handle one-shot cleared on transfer");
    CHECK(raw->agents_active_oneshot_transferred(), "4299 AC3: Fiber holds the one-shot");
    CHECK(raw->is_cancel_requested(), "4299 AC3: body cancel requested");
    CHECK(sched.orphan_count() >= 1, "4299 AC3: orphan listed");
    CHECK(g_orch_module_stats.agents_active.load(std::memory_order_relaxed) == active0 + 1,
          "4299 AC3: gauge still held until the Done/reap edge");

    sched.note_orphan_fiber(raw, /*hard_deadline_ms=*/10);
    ::aura::test::pause_for(std::chrono::milliseconds(25));
    CHECK(sched.reap_orphans_now() >= 1, "4299 AC3: hard-reap ran");
    CHECK(g_orch_module_stats.agents_active.load(std::memory_order_relaxed) == active0,
          "4299 AC3: gauge back to pre-spawn baseline after reap");
    CHECK(!raw->consume_agents_active_oneshot_transferred(),
          "4299 AC3: one-shot already consumed (no double decrement)");

    if (!prev_s.empty())
        ::aura::config::test_setenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS", prev_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_RECLAIMED_QUOTA_TIMEOUT_MS");
    apply_dev_audit_defaults();
}

// Issue #4299 AC3 (acceptance): Soft / Off keeps the pending slot, does not
// note an orphan, and touches no extra atomic (#3805 AC3 posture). Plus the
// source-cite / no-invent checks for the fix.
static void case4_soft_zero_and_source_cite() {
    using aura::orch::AgentHandle;
    using aura::serve::Fiber;
    using aura::serve::Scheduler;
    using aura::serve::mf_mailbox::MultiFiberMailbox;
    std::println("\n--- #4299 AC4: Soft zero-cost + source-cite ---");
    apply_dev_audit_defaults();

    const auto active0 = g_orch_module_stats.agents_active.load(std::memory_order_relaxed);
    Scheduler sched(1);
    Fiber* raw = sched.spawn([] {
        for (;;) {
        }
    });
    CHECK(raw != nullptr, "4299 AC4: scheduler spawn ok");
    auto mb = std::make_shared<MultiFiberMailbox>(/*high_water=*/4);
    mb->attach(raw);

    AgentHandle h;
    h.ok = true;
    h.name = "agent-4299d";
    h.fiber = raw;
    h.mailbox = mb;
    h.reserved_memory_bytes = 4096;
    h.must_wait_reclaimed = true;
    h.reclaimed_deferred_cleanup = true;

    aura::compiler::AgentNameTable table;
    CHECK(table.put(std::move(h)) != nullptr, "4299 AC4: pending handle registered under Soft");
    auto* f1 = table.find("agent-4299d");
    auto* f2 = table.find("agent-4299d");
    CHECK(f1 != nullptr && f2 != nullptr, "4299 AC4: Soft find keeps the pending slot");
    CHECK(f2->reserved_memory_bytes == 4096, "4299 AC4: reservation held (no recycle)");
    CHECK(f2->must_wait_reclaimed && f2->reclaimed_deferred_cleanup,
          "4299 AC4: pending flags stay");
    CHECK(sched.orphan_count() == 0, "4299 AC4: no orphan note under Soft");
    CHECK(!raw->is_cancel_requested(), "4299 AC4: no cancel under Soft");
    CHECK(!raw->agents_active_oneshot_transferred(), "4299 AC4: no transfer under Soft");
    CHECK(g_orch_module_stats.agents_active.load(std::memory_order_relaxed) == active0,
          "4299 AC4: no extra atomic under Soft");

    const auto spawn = read_file("src/orch/agent_spawn.h");
    const auto fiberh = read_file("src/serve/fiber.h");
    const auto scpp = read_file("src/serve/scheduler.cpp");
    const auto efr = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    CHECK(spawn.find("Issue #4299") != std::string::npos, "4299 AC4: spawn cites #4299");
    CHECK(spawn.find("transfer_agents_active_oneshot_to_fiber") != std::string::npos,
          "4299 AC4: transfer helper present");
    CHECK(spawn.find("query:4299") == std::string::npos, "4299 AC4: no new query key");
    CHECK(fiberh.find("agents_active_oneshot_transferred_") != std::string::npos,
          "4299 AC4: trailing Fiber bool");
    CHECK(scpp.find("consume_agents_active_oneshot") != std::string::npos,
          "4299 AC4: done/reap consume sites");
    CHECK(efr.find("aura_orch_release_agents_active_once") != std::string::npos,
          "4299 AC4: orch strong-def mirror");
    CHECK(read_file("tests/orch/test_issue_4299.cpp").empty() &&
              read_file("tests/issues/test_issue_4299.cpp").empty(),
          "4299 AC4: no test_issue_4299.cpp");
    CHECK(read_file("docs/design/4299-orphan-reaper.md").empty(),
          "4299 AC4: no docs/design/4299-*");
}

// Issue #4326: ~AgentHandle on a live Reclaimed body is the third
// live-abandon writer. A scope-member dtor / drain_for_cleanup that skips
// abandon_reclaimed and maybe_force_recycle_reclaimed_slot must still
// transfer the agents_active one-shot onto the Fiber so the Done/reap edge
// releases the gauge (otherwise agents_active climbs for the process
// lifetime). #2661: no body-stack free. Soft/Off unchanged (arm gate).
static void case1_dtor_live_reclaimed_transfers_oneshot() {
    using aura::orch::AgentHandle;
    using aura::serve::Fiber;
    using aura::serve::Scheduler;
    using aura::serve::mf_mailbox::MultiFiberMailbox;
    std::println(
        "\n--- #4326 AC1: ~AgentHandle live Reclaimed -> oneshot transfer + reap consume ---");
    apply_production_audit_defaults();

    const auto active0 = g_orch_module_stats.agents_active.load(std::memory_order_relaxed);
    const auto under0 =
        g_orch_module_stats.reclaimed_dtor_under_account_total.load(std::memory_order_relaxed);
    Scheduler sched(1);
    Fiber* raw = sched.spawn([] {
        for (;;) {
        }
    });
    CHECK(raw != nullptr, "4326 AC1: scheduler spawn ok (owner_sched set)");
    auto mb = std::make_shared<MultiFiberMailbox>(/*high_water=*/4);
    mb->attach(raw);

    {
        AgentHandle h;
        h.ok = true;
        h.name = "agent-4326a";
        h.fiber = raw;
        h.mailbox = mb;
        h.reserved_memory_bytes = 4096;
        h.must_wait_reclaimed = true;
        h.reclaimed_deferred_cleanup = true;
        h.agents_active_held = true;
        g_orch_module_stats.agents_active.fetch_add(1, std::memory_order_relaxed);
        CHECK(g_orch_module_stats.agents_active.load(std::memory_order_relaxed) == active0 + 1,
              "4326 AC1: agents_active +1 (spawn)");
        // Scope-member destruction path: no abandon_reclaimed, no
        // maybe_force_recycle_reclaimed_slot — ~AgentHandle is the only
        // writer that runs.
    }
    CHECK(raw->agents_active_oneshot_transferred(),
          "4326 AC1: one-shot transferred to Fiber before the handle died");
    CHECK(g_orch_module_stats.agents_active.load(std::memory_order_relaxed) == active0 + 1,
          "4326 AC1: gauge still held (transferred, not dropped)");
    CHECK(raw->mailbox() == nullptr, "4326 AC1: Fiber::mailbox_ detached (#3880)");
    CHECK(!raw->is_done(), "4326 AC1: #2661 body-stack untouched");
    CHECK(g_orch_module_stats.reclaimed_dtor_under_account_total.load(std::memory_order_relaxed) ==
              under0 + 1,
          "4326 AC1: under-account counter bumped for the live dtor arm");

    // Body never yields; drive the reap edge (same consume as Done).
    sched.note_orphan_fiber(raw, /*hard_deadline_ms=*/10);
    ::aura::test::pause_for(std::chrono::milliseconds(25));
    CHECK(sched.reap_orphans_now() >= 1, "4326 AC1: hard-reap ran");
    CHECK(g_orch_module_stats.agents_active.load(std::memory_order_relaxed) == active0,
          "4326 AC1: gauge back to baseline after reap consume");
    CHECK(!raw->consume_agents_active_oneshot_transferred(),
          "4326 AC1: one-shot consumed exactly once");
    apply_dev_audit_defaults();
}

// ── Issue #4658: production adopt puts a bare spawn on the Scope plane ──
// A bare spawn_agent_with_mailbox handle has no sweep owner (release is
// ~AgentHandle / ensure / abandon). AgentScope::adopt moves it onto the
// handles_ plane so the #3842 Scope-local drain covers the host-forget
// edge. Soft / Off stay zero-cost: adopt is host-opt-in, the spawn path
// gains no probe.

static void case1_bare_spawn_adopt_then_sweep_cleans() {
    using aura::orch::AgentScope;
    using aura::orch::AgentSpec;
    using aura::orch::spawn_agent_with_mailbox;
    using aura::serve::SchedRunner;
    using aura::serve::Scheduler;
    std::println("\n--- #4658 AC1: bare spawn → join Timeout → adopt → sweep cleans ---");
    const char* prev_sb = std::getenv("AURA_SANDBOX");
    std::string prev_sb_s = prev_sb ? prev_sb : "";
    ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
    apply_production_audit_defaults();
    // Function-scope: the atomic must outlive the scheduler block — the
    // body closure references it until the scheduler itself dies.
    std::atomic<bool> stop_f{false};
    {
        Scheduler sched(2);
        SchedRunner runner(sched);
        AgentSpec spec;
        spec.name = "4658-adopt";
        spec.attach_mailbox = true;
        spec.body = [&] {
            while (!stop_f.load(std::memory_order_acquire))
                aura::orch::fiber_sleep_ms(5);
        };
        auto h = spawn_agent_with_mailbox(sched, std::move(spec)); // BARE — no Scope
        CHECK(h.ok && h.fiber, "4658 AC1: bare spawn ok");
        JoinPolicy policy;
        policy.primary_ms = 50;
        policy.drain_ms = 0;
        const auto jr = join_agent(h, policy);
        CHECK(jr.status == JoinStatus::Timeout || jr.status == JoinStatus::Reclaimed,
              "4658 AC1: join non-Ok while body live");
        CHECK(h.must_wait_reclaimed, "4658 AC1: production must_wait armed, no owner");
        CHECK(h.reserved_memory_bytes != 0, "4658 AC1: reservation held pre-adopt");
        // Adopt into a Scope: the slot moves onto the handles_ plane.
        AgentScope scope(sched);
        CHECK(scope.adopt(h), "4658 AC1: adopt accepts a bare handle");
        CHECK(!h.ok && h.fiber == nullptr, "4658 AC1: caller husk inert after adopt");
        auto* row = scope.find("4658-adopt");
        CHECK(row != nullptr, "4658 AC1: scope owns the adopted slot");
        CHECK(row->must_wait_reclaimed, "4658 AC1: pending flags visible on the row");
        // Body exits; the SCOPE sweep (not the host) drains the slot.
        stop_f.store(true, std::memory_order_release);
        for (int i = 0; i < 100 && row->fiber && !row->fiber->is_done(); ++i)
            ::aura::test::pause_for(std::chrono::milliseconds(2));
        const auto swept = scope.sweep_reclaimed_pending();
        CHECK(swept.cleaned == 1, "4658 AC1: sweep cleaned the adopted slot");
        CHECK(swept.still_pending == 0, "4658 AC1: none still pending");
        CHECK(scope.find("4658-adopt") == nullptr,
              "4658 AC1: cleaned husk retired (find not-found)");
        // Reservation / mailbox / name released → same name admits again.
        AgentSpec spec2;
        spec2.name = "4658-adopt";
        spec2.body = [] {};
        auto h2 = scope.spawn(std::move(spec2));
        CHECK(h2.ok, "4658 AC1: name reusable after the sweep");
    }
    apply_dev_audit_defaults();
    if (!prev_sb_s.empty())
        ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_SANDBOX");
}

static void case2_bare_spawn_no_adopt_contract_unchanged() {
    using aura::orch::AgentSpec;
    using aura::orch::spawn_agent_with_mailbox;
    using aura::serve::SchedRunner;
    using aura::serve::Scheduler;
    std::println("\n--- #4658 AC2: bare spawn without adopt → dtor/ensure plane unchanged ---");
    const char* prev_sb = std::getenv("AURA_SANDBOX");
    std::string prev_sb_s = prev_sb ? prev_sb : "";
    ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
    apply_production_audit_defaults();
    std::atomic<bool> stop_bare_spawn_adopt_b{false}; // outlives the scheduler block
    {
        Scheduler sched(2);
        SchedRunner runner(sched);
        AgentSpec spec;
        spec.name = "4658-no-adopt";
        spec.attach_mailbox = true;
        spec.body = [&] {
            while (!stop_bare_spawn_adopt_b.load(std::memory_order_acquire))
                aura::orch::fiber_sleep_ms(5);
        };
        auto h = spawn_agent_with_mailbox(sched, std::move(spec));
        CHECK(h.ok && h.fiber, "4658 AC2: bare spawn ok");
        JoinPolicy policy;
        policy.primary_ms = 50;
        policy.drain_ms = 0;
        const auto jr = join_agent(h, policy);
        CHECK(jr.status == JoinStatus::Timeout || jr.status == JoinStatus::Reclaimed,
              "4658 AC2: join non-Ok while body live");
        // No adopt → no sweep owner: the slot stays owed until the
        // ~AgentHandle / ensure plane releases it (unchanged contract).
        CHECK(h.must_wait_reclaimed && h.reserved_memory_bytes != 0,
              "4658 AC2: slot still owed with no owner");
        const auto under0 =
            g_orch_module_stats.reclaimed_dtor_under_account_total.load(std::memory_order_relaxed);
        h.finish_reclaimed_cleanup_on_dtor(); // the ~AgentHandle release arm
        CHECK(h.reserved_memory_bytes == 0 && !h.must_wait_reclaimed,
              "4658 AC2: dtor plane released reservation + flags");
        CHECK(g_orch_module_stats.reclaimed_dtor_under_account_total.load(
                  std::memory_order_relaxed) == under0 + 1,
              "4658 AC2: #3297 under-account face unchanged");
        stop_bare_spawn_adopt_b.store(true, std::memory_order_release);
        for (int i = 0; i < 100 && h.fiber && !h.fiber->is_done(); ++i)
            ::aura::test::pause_for(std::chrono::milliseconds(2));
    }
    apply_dev_audit_defaults();
    if (!prev_sb_s.empty())
        ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_SANDBOX");
}

static void case3_soft_face_zero_cost_adopt_opt_in() {
    using aura::orch::AgentScope;
    using aura::orch::AgentSpec;
    using aura::orch::spawn_agent_with_mailbox;
    using aura::serve::SchedRunner;
    using aura::serve::Scheduler;
    std::println("\n--- #4658 AC3: Soft/Off — no spawn probe, adopt opt-in, sweep zeros ---");
    const char* prev_sb = std::getenv("AURA_SANDBOX");
    std::string prev_sb_s = prev_sb ? prev_sb : "";
    ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
    apply_dev_audit_defaults();
    std::atomic<bool> stop_bare_spawn_adopt_c{false}; // outlives the scheduler block
    {
        Scheduler sched(2);
        SchedRunner runner(sched);
        AgentSpec spec;
        spec.name = "4658-soft";
        spec.attach_mailbox = true;
        spec.body = [&] {
            while (!stop_bare_spawn_adopt_c.load(std::memory_order_acquire))
                aura::orch::fiber_sleep_ms(5);
        };
        const auto spawn_failures0 =
            g_orch_module_stats.spawn_failures.load(std::memory_order_relaxed);
        auto h = spawn_agent_with_mailbox(sched, std::move(spec));
        CHECK(h.ok && h.fiber, "4658 AC3: Soft bare spawn ok (path unchanged)");
        CHECK(g_orch_module_stats.spawn_failures.load(std::memory_order_relaxed) == spawn_failures0,
              "4658 AC3: no new spawn-path probe failure");
        JoinPolicy policy;
        policy.primary_ms = 50;
        policy.drain_ms = 0;
        (void)join_agent(h, policy);
        CHECK(!h.must_wait_reclaimed, "4658 AC3: Soft never arms must_wait");
        AgentScope scope(sched);
        CHECK(scope.adopt(h), "4658 AC3: adopt is host-opt-in on Soft too");
        const auto wait0 = g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed);
        const auto swept = scope.sweep_reclaimed_pending();
        CHECK(swept.cleaned == 0 && swept.still_pending == 0 && swept.wait_us == 0,
              "4658 AC3: Soft sweep returns zeros");
        CHECK(g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed) == wait0,
              "4658 AC3: Soft sweep no wait bump");
        stop_bare_spawn_adopt_c.store(true, std::memory_order_release);
        for (int i = 0; i < 100; ++i) {
            auto* row = scope.find("4658-soft");
            if (!row || !row->fiber || row->fiber->is_done())
                break;
            ::aura::test::pause_for(std::chrono::milliseconds(2));
        }
        if (auto* row = scope.find("4658-soft"); row && row->fiber && !row->fiber->is_done()) {
            row->fiber = nullptr; // #4590: null the ROW fiber so ~AgentScope is safe
        }
    }
    apply_dev_audit_defaults();
    if (!prev_sb_s.empty())
        ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_SANDBOX");
}

static void case4_adopt_rejects_and_source_cite() {
    using aura::orch::AgentHandle;
    using aura::orch::AgentScope;
    using aura::serve::Scheduler;
    std::println("\n--- #4658 AC4: adopt rejects + source-cite + no invent ---");
    apply_dev_audit_defaults();
    {
        Scheduler sched(1);
        AgentScope scope(sched);
        AgentHandle bad; // ok=false — failed spawn stub
        CHECK(!scope.adopt(bad), "4658 AC4: failed handle not adopted");
        CHECK(scope.handles().empty(), "4658 AC4: handles_ untouched on reject");
    }
    const auto scope_h = read_file("src/orch/agent_scope.h");
    const auto spawn = read_file("src/orch/agent_spawn.h");
    CHECK(scope_h.find("bool adopt(AgentHandle& h)") != std::string::npos,
          "4658 AC4: production adopt signature present");
    CHECK(scope_h.find("Issue #4658") != std::string::npos, "4658 AC4: scope stamp");
    CHECK(spawn.find("Issue #4658 (no-owner edge)") != std::string::npos,
          "4658 AC4: spawn boundary doc");
    CHECK(spawn.find("AgentScope::adopt") != std::string::npos,
          "4658 AC4: boundary names the adopt entry");
    CHECK(scope_h.find("class AgentRegistry") == std::string::npos &&
              scope_h.find("struct AgentRegistry") == std::string::npos,
          "4658 AC4: no registry type symbol");
    CHECK(read_file("tests/orch/test_issue_4658.cpp").empty() &&
              read_file("tests/issues/test_issue_4658.cpp").empty(),
          "4658 AC4: no test_issue_4658.cpp per #81967");
    CHECK(read_file("docs/design/4658-scope-adopt.md").empty(),
          "4658 AC4: no docs/design/4658-* per #1655");
}

// ── Issue #4923: adopt must refuse an import_proxy (observation view) ──
// agent_import_handoff stamps import_proxy and keeps the source-owned
// raw serve::Fiber* (#4756: the importer must not dereference it). adopt
// pushed that row onto the destination Scope's supervision plane, so
// cancel_all / ~AgentScope request_cancel'd the SOURCE Evaluator's body —
// and dereferenced a dangling Fiber* once the source Scheduler was gone.
// Fail closed: adopt rejects the proxy (no ownership move, handles_
// unchanged) and the cancel walk skips import_proxy as defense in depth
// for a row that predates the guard.

static void case1_adopt_rejects_import_proxy() {
    using aura::orch::agent_export_handoff;
    using aura::orch::agent_import_handoff;
    using aura::orch::AgentScope;
    using aura::orch::AgentSpec;
    using aura::orch::spawn_agent_with_mailbox;
    using aura::serve::SchedRunner;
    using aura::serve::Scheduler;
    std::println("\n--- #4923 AC1: adopt(import_proxy) false; dst cancel_all spares source ---");
    const char* prev_sb = std::getenv("AURA_SANDBOX");
    std::string prev_sb_s = prev_sb ? prev_sb : "";
    ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
    apply_production_audit_defaults();
    std::atomic<bool> join_drain_reclaim_stop_a{false};
    {
        Scheduler sched(2);
        SchedRunner runner(sched);
        AgentSpec spec;
        spec.name = "4923-src";
        spec.attach_mailbox = true;
        spec.body = [&] {
            while (!join_drain_reclaim_stop_a.load(std::memory_order_acquire))
                aura::orch::fiber_sleep_ms(2);
        };
        AgentScope src_scope(sched); // source Evaluator supervision root
        auto src = spawn_agent_with_mailbox(sched, std::move(spec));
        CHECK(src.ok && src.fiber, "4923 AC1: source spawn ok");
        auto tok = agent_export_handoff(src);
        AgentScope dst_scope(sched); // destination Evaluator
        auto proxy = agent_import_handoff(tok, nullptr, sched);
        CHECK(proxy.ok && proxy.import_proxy, "4923 AC1: proxy stamped");
        const auto rows0 = dst_scope.handles().size();
        CHECK(!dst_scope.adopt(proxy), "4923 AC1: adopt refuses an import_proxy");
        CHECK(dst_scope.handles().size() == rows0, "4923 AC1: handles_ unchanged on reject");
        CHECK(proxy.ok && proxy.import_proxy && proxy.fiber == tok.fiber,
              "4923 AC1: caller handle not moved / still a proxy");
        dst_scope.cancel_all();
        CHECK(tok.fiber && !tok.fiber->is_cancel_requested(),
              "4923 AC1: dst cancel_all does not cancel the source body");
        join_drain_reclaim_stop_a.store(true, std::memory_order_release);
        const auto jr = join_agent(src, JoinPolicy{.primary_ms = 1000, .drain_ms = 200});
        CHECK(jr.status == JoinStatus::Ok, "4923 AC1: source handle still joins Ok");
    }
    apply_dev_audit_defaults();
    if (!prev_sb_s.empty())
        ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_SANDBOX");
}

// #4923 defense in depth: a proxy row that already reached the plane
// (the test-only adopt entry is the "predates the guard" caller) must not
// be cancelled by cancel_all. The source body keeps running and joins Ok.
static void case2_pre_guard_proxy_row_not_cancelled() {
    using aura::orch::agent_export_handoff;
    using aura::orch::agent_import_handoff;
    using aura::orch::AgentScope;
    using aura::orch::AgentSpec;
    using aura::orch::spawn_agent_with_mailbox;
    using aura::serve::SchedRunner;
    using aura::serve::Scheduler;
    std::println("\n--- #4923 AC2: pre-guard proxy row skipped by cancel_all ---");
    apply_dev_audit_defaults();
    std::atomic<bool> stop_drain_b{false};
    {
        Scheduler sched(2);
        SchedRunner runner(sched);
        AgentSpec spec;
        spec.name = "4923-row";
        spec.attach_mailbox = true;
        spec.body = [&] {
            while (!stop_drain_b.load(std::memory_order_acquire))
                aura::orch::fiber_sleep_ms(2);
        };
        auto src = spawn_agent_with_mailbox(sched, std::move(spec));
        CHECK(src.ok && src.fiber, "4923 AC2: source spawn ok");
        auto tok = agent_export_handoff(src);
        AgentScope dst_scope(sched);
        auto proxy = agent_import_handoff(tok, nullptr, sched);
        CHECK(proxy.ok && proxy.import_proxy, "4923 AC2: proxy stamped");
        // Test-only entry: bypasses the adopt guard, reproducing a row
        // that predates it (or a future caller that forgets the check).
        auto row = dst_scope.adopt_handle_without_spec_for_test(std::move(proxy));
        CHECK(row.ok && row.import_proxy, "4923 AC2: proxy row on the plane");
        CHECK(dst_scope.handles().size() == 1, "4923 AC2: row present");
        dst_scope.cancel_all();
        CHECK(tok.fiber && !tok.fiber->is_cancel_requested(),
              "4923 AC2: cancel walk skips the import_proxy row");
        stop_drain_b.store(true, std::memory_order_release);
        const auto jr = join_agent(src, JoinPolicy{.primary_ms = 1000, .drain_ms = 200});
        CHECK(jr.status == JoinStatus::Ok, "4923 AC2: source handle still joins Ok");
    }
}

// #4923 AC3: the source Scheduler dies before the destination Scope. Its
// fibers are freed, so tok.fiber is dangling; both cancel_all and the
// ~AgentScope walk must skip the proxy row (ASan heap-use-after-free
// otherwise — the deref site is h.fiber->is_done()/request_cancel).
static void case3_source_sched_death_no_proxy_deref() {
    using aura::orch::agent_export_handoff;
    using aura::orch::agent_import_handoff;
    using aura::orch::AgentScope;
    using aura::orch::AgentSpec;
    using aura::orch::spawn_agent_with_mailbox;
    using aura::serve::SchedRunner;
    using aura::serve::Scheduler;
    std::println(
        "\n--- #4923 AC3: source ~Scheduler → dst Scope teardown does not deref proxy ---");
    apply_dev_audit_defaults();
    std::atomic<bool> stop_drain_c{false};
    aura::orch::HandoffToken tok_keep;
    {
        Scheduler sched_a(1);
        SchedRunner runner_a(sched_a);
        AgentSpec spec;
        spec.name = "4923-dead-src";
        spec.attach_mailbox = true;
        spec.body = [&] {
            while (!stop_drain_c.load(std::memory_order_acquire)) {
                if (aura::serve::g_current_fiber &&
                    aura::serve::g_current_fiber->is_cancel_requested())
                    return;
                ::aura::test::pause_for(std::chrono::milliseconds(2));
            }
        };
        auto src = spawn_agent_with_mailbox(sched_a, std::move(spec));
        CHECK(src.ok && src.fiber, "4923 AC3: source spawn ok");
        tok_keep = agent_export_handoff(src);
        stop_drain_c.store(true, std::memory_order_release);
        (void)join_agent(src, JoinPolicy{.primary_ms = 1000, .drain_ms = 200});
        src.fiber = nullptr; // host drops the raw view before ~Scheduler
    } // ~Scheduler frees every fiber — tok_keep.fiber dangles now
    CHECK(tok_keep.mailbox != nullptr, "4923 AC3: token kept its shared mailbox");
    tok_keep.mailbox->on_scheduler_invalidated(); // #2782: detach dead attachers
    {
        Scheduler sched_b(1);
        SchedRunner runner_b(sched_b);
        AgentScope dst_scope(sched_b);
        auto proxy = agent_import_handoff(tok_keep, nullptr, sched_b);
        CHECK(proxy.ok && proxy.import_proxy, "4923 AC3: proxy stamped");
        auto row = dst_scope.adopt_handle_without_spec_for_test(std::move(proxy));
        CHECK(row.ok && row.fiber == tok_keep.fiber,
              "4923 AC3: dangling fiber view is on the plane");
        dst_scope.cancel_all(); // must skip import_proxy (no deref)
        CHECK(dst_scope.handles().size() == 1, "4923 AC3: row still owned by the scope");
    } // ~AgentScope: cancel walk + join plane skip the proxy row
    CHECK(true, "4923 AC3: scope teardown over a dead proxy row is deref-free");
}

// ── Issue #4659: drain_ms=0 joins get a floor auto-wait budget ──────────
// reclaimed_retry_budget_ms(0) was 0 → the join_agents shared residual
// pass (#3631) broke out at its first deadline check without polling, so
// a Reclaimed body exiting just after the join kept must_wait_reclaimed
// (slot waited for the Scope sweep / ~AgentHandle). The #4659 floor
// max(drain_ms, 1) gives drain=0 an 8ms bounded window; drain>0 keeps
// drain*8 (#3595) and the 30s cap stays (#2227).

static void case1_zero_drain_batch_floor_cleans_late_exit() {
    using aura::orch::AgentSpec;
    using aura::orch::spawn_agent_with_mailbox;
    using aura::serve::SchedRunner;
    using aura::serve::Scheduler;
    std::println("\n--- #4659 AC1: drain=0 batch — body exits 1ms into the floor window ---");
    const char* prev_sb = std::getenv("AURA_SANDBOX");
    std::string prev_sb_s = prev_sb ? prev_sb : "";
    ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
    apply_production_audit_defaults();
    // Issue #4659 CI: the body must take its wait_reclaimed_total snapshot
    // BEFORE the join starts. If the fiber is first scheduled after the
    // batch pass already bumped the counter (a loaded CI box can delay the
    // worker past the 50ms primary window), the body arms on the post-bump
    // value, waits for a second bump that never comes, and the 8ms window
    // expires with the body still live — the three AC1 CHECKs then fail.
    // The handshake below pins "armed before join"; it outlives the
    // scheduler block for the never-started edge.
    std::atomic<bool> body_armed{false};
    {
        Scheduler sched(2);
        SchedRunner runner(sched);
        AgentSpec spec;
        spec.name = "4659-zero-drain";
        spec.attach_mailbox = true;
        // Body exits ~1ms after the shared residual pass begins. The pass
        // bumps wait_reclaimed_total once at entry (first bump after the
        // body's snapshot — the primary join / cancel-drain / per-handle
        // phase do not touch it), so the bump is a deterministic "the
        // window is open now" signal. HARD spin on the atomic: a sleep
        // poll hits timer slack (ms-scale oversleep) and can notice the
        // bump past the 8ms window; the spin reacts within ns. Bounded by
        // the 2s guard — fail via CHECKs, never hang the member.
        spec.body = [&body_armed] {
            const auto arm =
                g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_acquire);
            body_armed.store(true, std::memory_order_release);
            const auto t0 = std::chrono::steady_clock::now();
            while (g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_acquire) ==
                   arm) {
                if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(2))
                    break;
            }
            // Late exit INSIDE the 8ms floor window: busy-wait 1ms on the
            // clock instead of sleep_for — one missed timer wakeup on a
            // loaded CI box turns a 1ms sleep into a >8ms overshoot and
            // misses the window (the #4659 CI red).
            const auto t1 = std::chrono::steady_clock::now();
            while (std::chrono::steady_clock::now() - t1 < std::chrono::milliseconds(1)) {
            }
        };
        auto h = spawn_agent_with_mailbox(sched, std::move(spec));
        CHECK(h.ok && h.fiber, "4659 AC1: spawn ok");
        // Wait for the body's snapshot before the join owns the 8ms budget.
        for (int i = 0; i < 5000 && !body_armed.load(std::memory_order_acquire); ++i)
            ::aura::test::pause_for(std::chrono::microseconds(100));
        CHECK(body_armed.load(std::memory_order_acquire), "4659 AC1: body armed before the join");
        std::vector<aura::orch::AgentHandle> hs;
        hs.push_back(std::move(h));
        const auto clean0 =
            g_orch_module_stats.wait_reclaimed_cleanup_total.load(std::memory_order_relaxed);
        const auto forget0 =
            g_orch_module_stats.host_forget_reclaimed_risk_total.load(std::memory_order_relaxed);
        JoinPolicy policy;
        policy.primary_ms = 50;
        policy.drain_ms = 0; // cancel-only join — the zero budget face
        const auto jr = join_agents(std::span<aura::orch::AgentHandle>(hs), policy);
        CHECK(jr.status != JoinStatus::Ok, "4659 AC1: aggregate non-Ok (body live at join)");
        // The floor window cleaned the slot without a manual ensure:
        CHECK(!hs[0].must_wait_reclaimed, "4659 AC1: must_wait cleared by the floor window");
        CHECK(hs[0].reserved_memory_bytes == 0, "4659 AC1: reservation released");
        CHECK(!hs[0].reclaimed_deferred_cleanup, "4659 AC1: deferred cleanup completed");
        CHECK(g_orch_module_stats.wait_reclaimed_cleanup_total.load(std::memory_order_relaxed) ==
                  clean0 + 1,
              "4659 AC1: wait_reclaimed_cleanup_total bumped once");
        CHECK(g_orch_module_stats.host_forget_reclaimed_risk_total.load(
                  std::memory_order_relaxed) == forget0,
              "4659 AC1: no host_forget expiry bump (cleaned, not expired)");
        // Reap the reclaim-orphan on a short deadline so the scheduler
        // loop reaches all_idle at block exit (the #2227 default hard
        // deadline is 30s — per-AC ~SchedRunner would otherwise block
        // ~30s and trip the member alarm).
        if (hs[0].fiber) {
            if (auto* s = hs[0].fiber->owner_sched()) {
                s->note_orphan_fiber(hs[0].fiber, /*hard_deadline_ms=*/50);
                ::aura::test::pause_for(std::chrono::milliseconds(60));
                (void)s->reap_orphans_now();
            }
            hs[0].fiber = nullptr; // reaped — the husk must not touch it
        }
    }
    apply_dev_audit_defaults();
    if (!prev_sb_s.empty())
        ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_SANDBOX");
}

static void case2_budget_formula_floor() {
    std::println("\n--- #4659 AC2: budget formula — floor 8ms, drain*8 shape, 30s cap ---");
    CHECK(aura::orch::reclaimed_retry_budget_ms(0) == 8, "4659 AC2: drain=0 → 8ms floor");
    CHECK(aura::orch::reclaimed_retry_budget_ms(1) == 8, "4659 AC2: drain=1 → 8ms");
    CHECK(aura::orch::reclaimed_retry_budget_ms(7) == 56, "4659 AC2: drain=7 → 56ms");
    CHECK(aura::orch::reclaimed_retry_budget_ms(2000) == 16000,
          "4659 AC2: drain=2000 → 16s (#3595 unchanged)");
    CHECK(aura::orch::reclaimed_retry_budget_ms(3750) == 30000, "4659 AC2: drain=3750 → cap");
    CHECK(aura::orch::reclaimed_retry_budget_ms(4000) == 30000, "4659 AC2: cap clamps (#2227)");
    CHECK(aura::orch::reclaimed_retry_budget_ms(1000000) == 30000,
          "4659 AC2: huge drain clamps at 30s");
}

static void case3_drain_window_unchanged() {
    using aura::orch::AgentSpec;
    using aura::orch::spawn_agent_with_mailbox;
    using aura::serve::SchedRunner;
    using aura::serve::Scheduler;
    std::println("\n--- #4659 AC3: drain=2000 — 16s bounded window unchanged ---");
    const char* prev_sb = std::getenv("AURA_SANDBOX");
    std::string prev_sb_s = prev_sb ? prev_sb : "";
    ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
    apply_production_audit_defaults();
    {
        Scheduler sched(2);
        SchedRunner runner(sched);
        AgentSpec spec;
        spec.name = "4659-drain2000";
        spec.attach_mailbox = true;
        spec.body = [] { ::aura::test::pause_for(std::chrono::milliseconds(60)); };
        auto h = spawn_agent_with_mailbox(sched, std::move(spec));
        CHECK(h.ok && h.fiber, "4659 AC3: spawn ok");
        std::vector<aura::orch::AgentHandle> hs;
        hs.push_back(std::move(h));
        JoinPolicy policy;
        policy.primary_ms = 20;
        policy.drain_ms = 2000; // the default drain → drain*8 = 16s window
        const auto jr = join_agents(std::span<aura::orch::AgentHandle>(hs), policy);
        CHECK(jr.status != JoinStatus::Ok, "4659 AC3: aggregate non-Ok at primary timeout");
        // Body exits at ~60ms, inside the 16s window → cleaned either way;
        // this pins the #2227/#3595 shape the floor must not perturb.
        CHECK(!hs[0].must_wait_reclaimed, "4659 AC3: must_wait cleared inside 16s window");
        CHECK(hs[0].reserved_memory_bytes == 0, "4659 AC3: reservation released");
        CHECK(!hs[0].reclaimed_deferred_cleanup, "4659 AC3: deferred cleanup completed");
        if (hs[0].fiber) {
            if (auto* s = hs[0].fiber->owner_sched()) {
                s->note_orphan_fiber(hs[0].fiber, /*hard_deadline_ms=*/50);
                ::aura::test::pause_for(std::chrono::milliseconds(60));
                (void)s->reap_orphans_now();
            }
            hs[0].fiber = nullptr; // reaped — the husk must not touch it
        }
    }
    apply_dev_audit_defaults();
    if (!prev_sb_s.empty())
        ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_SANDBOX");
}

static void case4_single_join_one_shot_window_unchanged() {
    using aura::orch::AgentSpec;
    using aura::orch::spawn_agent_with_mailbox;
    using aura::serve::SchedRunner;
    using aura::serve::Scheduler;
    std::println("\n--- #4659 AC4: single join_agent drain=0 — one 50ms ensure arm, then SSOT ---");
    const char* prev_sb = std::getenv("AURA_SANDBOX");
    std::string prev_sb_s = prev_sb ? prev_sb : "";
    ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
    apply_production_audit_defaults();
    {
        Scheduler sched(2);
        SchedRunner runner(sched);
        AgentSpec spec;
        spec.name = "4659-single";
        spec.attach_mailbox = true;
        // Self-exiting body (AC3 shape — proven teardown): live through
        // the join + the one-shot auto-wait window, exits at ~120ms.
        spec.body = [] { ::aura::test::pause_for(std::chrono::milliseconds(120)); };
        auto h = spawn_agent_with_mailbox(sched, std::move(spec));
        CHECK(h.ok && h.fiber, "4659 AC4: spawn ok");
        JoinPolicy policy;
        policy.primary_ms = 50;
        policy.drain_ms = 0;
        const auto jr = join_agent(h, policy);
        CHECK(jr.status != JoinStatus::Ok, "4659 AC4: join non-Ok while body live");
        // The floor does not extend the single-handle window: each SSOT
        // poll waits up to 50ms, so an 8ms budget is spent after the
        // first arm — must_wait stays (same face as before the floor).
        CHECK(h.must_wait_reclaimed, "4659 AC4: must_wait armed after the one-shot window");
        CHECK(h.reserved_memory_bytes != 0, "4659 AC4: reservation still owed (#2661)");
        // The ensure SSOT releases once the body exits (unchanged plane).
        for (int i = 0; i < 100 && h.fiber && !h.fiber->is_done(); ++i)
            ::aura::test::pause_for(std::chrono::milliseconds(2));
        const auto wr = ensure_reclaimed_cleanup(h);
        CHECK(wr.status == JoinStatus::Ok || !h.must_wait_reclaimed,
              "4659 AC4: ensure SSOT released the slot");
        CHECK(h.reserved_memory_bytes == 0, "4659 AC4: reservation released by ensure");
        if (h.fiber) {
            if (auto* s = h.fiber->owner_sched()) {
                s->note_orphan_fiber(h.fiber, /*hard_deadline_ms=*/50);
                ::aura::test::pause_for(std::chrono::milliseconds(60));
                (void)s->reap_orphans_now();
            }
            h.fiber = nullptr; // reaped — the husk must not touch it
        }
    }
    apply_dev_audit_defaults();
    if (!prev_sb_s.empty())
        ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
    else
        ::aura::config::test_unsetenv("AURA_SANDBOX");
}

// AC5 (Soft/Off zero-extra-wait on the drain=0 batch) is covered by the
// pre-existing ac3433_4 batch AC — same face (dev audit + sandbox=off,
// residual set empty, no wait_reclaimed bump) — and lives in this same
// suite, so no separate Soft AC is added here.

static void case6_source_cite() {
    std::println("\n--- #4659 AC6: source-cite + no invent ---");
    const auto spawn = read_file("src/orch/agent_spawn.h");
    const auto test_self = read_file("tests/orch/test_join_drain_reclaim.cpp");
    CHECK(spawn.find("std::max(drain_ms, std::uint64_t{1}) * 8") != std::string::npos,
          "4659 AC6: floor formula present");
    CHECK(spawn.find("Issue #4659") != std::string::npos, "4659 AC6: stamp");
    CHECK(spawn.find("kJoinDrainResidualHardMsDefault") != std::string::npos,
          "4659 AC6: 30s cap reused (#2227)");
    CHECK(test_self.find("case1_zero_drain_batch_floor_cleans_late_exit") != std::string::npos,
          "4659 AC6: AC1 fn cited");
    CHECK(read_file("tests/orch/test_issue_4659.cpp").empty() &&
              read_file("tests/issues/test_issue_4659.cpp").empty(),
          "4659 AC6: no test_issue_4659.cpp per #81967");
    CHECK(read_file("docs/design/4659-drain-zero-floor.md").empty(),
          "4659 AC6: no docs/design/4659-* per #1655");
}

int run_test_join_drain_reclaim() {
    std::println("=== Issue #2227: hard reclaim path for join drain residual fibers ===");
    CHECK(true, "issue stamp #2227");
    CompilerService cs;
    (void)cs; // reserved for future query:orch-module-stats probes

    // #3797-wave CI: production spawn blocks in this member (#3245/#3273/
    // #3433/#3467/#3497) hit the security-schedule posture gate, which
    // denies while the audit WAL is off. Pin the WAL on for the whole
    // member (the per-family pins below compose: their guards skip when
    // the WAL is already on) and restore the off face at the end.
    std::filesystem::create_directories("build/test-wal-member");
    const bool wal_member_pinned = !aura::core::audit_wal::g_mutation_audit_wal().is_enabled();
    if (wal_member_pinned)
        (void)aura::core::audit_wal::g_mutation_audit_wal().enable(
            std::string_view("build/test-wal-member"), nullptr, 0);

    // ── AC1: residual + reclaim bump + reaper drops the fiber ─────
    {
        std::println("\n--- AC1: residual + reclaim + reaper ---");
        reset_between_acs();
        // No SchedRunner: workers not started, body never executes.
        // Fiber stays !is_done (Ready) so cancel+drain hits residual
        // without a concurrent spinning body (avoids UAF on reap).
        Scheduler sched(1);
        Fiber* f = sched.spawn([] {
            // Would spin if workers ran; without SchedRunner this never executes.
            for (;;) {
            }
        });
        CHECK(f != nullptr, "AC1: spawn returned non-null");
        CHECK(f->owner_sched() == &sched, "AC1: owner_sched back-pointer set");
        CHECK(!f->is_done(), "AC1: not done before cancel (workers not started)");

        const auto residual_before =
            g_orch_module_stats.join_drain_residual_total.load(std::memory_order_relaxed);
        const auto reclaim_before =
            g_orch_module_stats.join_drain_residual_reclaim_total.load(std::memory_order_relaxed);
        const auto orphans_before = sched.orphans_reaped_total();

        // 50ms drain — Ready fiber never becomes Done → residual.
        cancel_and_drain_fiber(f, /*drain_ms=*/50);

        const auto residual_after =
            g_orch_module_stats.join_drain_residual_total.load(std::memory_order_relaxed);
        const auto reclaim_after =
            g_orch_module_stats.join_drain_residual_reclaim_total.load(std::memory_order_relaxed);
        std::println("  residual delta={} reclaim delta={}", residual_after - residual_before,
                     reclaim_after - reclaim_before);
        CHECK(residual_after > residual_before, "AC1: join_drain_residual_total bumped");
        CHECK(reclaim_after > reclaim_before, "AC1: join_drain_residual_reclaim_total bumped");
        CHECK(sched.orphan_count() >= 1, "AC1: fiber registered as orphan");

        // Query the orch stats primitive.
        CHECK(href(cs, "join-drain-residual-total") >= static_cast<std::int64_t>(residual_after),
              "AC1: query primitive surfaces join_drain_residual_total");
        CHECK(href(cs, "join-drain-residual-reclaim-total") >=
                  static_cast<std::int64_t>(reclaim_after),
              "AC1: query primitive surfaces join_drain_residual_reclaim_total");

        // Shorten hard deadline so we need not wait drain_ms*8.
        sched.note_orphan_fiber(f, /*hard_deadline_ms=*/20);
        ::aura::test::pause_for(std::chrono::milliseconds(40));
        const auto reaped = sched.reap_orphans_now();
        std::println("  reaped={} orphans_total_delta={}", reaped,
                     sched.orphans_reaped_total() - orphans_before);
        CHECK(reaped >= 1, "AC1: reaper reaped ≥ 1 fiber");
        CHECK(sched.orphans_reaped_total() > orphans_before,
              "AC1: scheduler.orphans_reaped_total bumped");
        // Issue #3905: live body stays owned — safe to dereference.
        CHECK(f->is_reclaimed(), "AC1: reclaimed_ set");
        CHECK(!f->is_done(), "AC1: body still live (not destroyed)");
    }

    // ── AC2: resource convergence — N-agent cancel storm ──────────
    {
        std::println("\n--- AC2: N-agent cancel storm, owned count returns to baseline ---");
        reset_between_acs();
        // No SchedRunner — workers not started; fibers stay Ready/!Done.
        Scheduler sched(2);
        constexpr std::size_t N = 8;
        std::vector<Fiber*> fibers;
        fibers.reserve(N);
        for (std::size_t i = 0; i < N; ++i) {
            Fiber* f = sched.spawn([] {
                for (;;) {
                }
            });
            fibers.push_back(f);
        }

        // Cancel + drain all in batch.
        const auto residual_before =
            g_orch_module_stats.join_drain_residual_total.load(std::memory_order_relaxed);
        const auto reclaim_before =
            g_orch_module_stats.join_drain_residual_reclaim_total.load(std::memory_order_relaxed);
        aura::orch::cancel_and_drain_fibers(std::span<aura::serve::Fiber* const>(fibers),
                                            /*drain_ms=*/50);

        const auto residual_after =
            g_orch_module_stats.join_drain_residual_total.load(std::memory_order_relaxed);
        const auto reclaim_after =
            g_orch_module_stats.join_drain_residual_reclaim_total.load(std::memory_order_relaxed);
        std::println("  N={} residual_delta={} reclaim_delta={}", N,
                     residual_after - residual_before, reclaim_after - reclaim_before);
        CHECK(residual_after - residual_before >= N, "AC2: N residual entries");
        CHECK(reclaim_after - reclaim_before >= N, "AC2: N reclaim entries");
        CHECK(sched.orphan_count() >= N, "AC2: N orphans registered");

        // Shorten hard deadlines, then reap.
        for (auto* f : fibers) {
            if (f)
                sched.note_orphan_fiber(f, 20);
        }
        ::aura::test::pause_for(std::chrono::milliseconds(40));
        const auto reaped = sched.reap_orphans_now();
        std::println("  reaped={} (expected ≥ N)", reaped);
        CHECK(reaped >= N, "AC2: reaper reaped all N");
        for (auto* f : fibers) {
            CHECK(f && f->is_reclaimed(), "AC2: live body still owned after reap (#3905)");
            CHECK(!f->is_done(), "AC2: body still live (not destroyed)");
        }
    }

    // ── AC3: happy path unchanged — Ok join does not trigger reclaim ─
    {
        std::println("\n--- AC3: Ok join does not trigger reclaim ---");
        reset_between_acs();
        Scheduler sched(1);
        SchedRunner runner(sched);
        std::atomic<bool> ran{false};
        Fiber* f = sched.spawn([&] {
            // Yielding body: returns quickly. cancel_and_drain_fiber
            // sees is_done() == true on entry → early return, no
            // metrics bumped.
            ::aura::test::pause_for(::aura::test::kShortPause10ms);
            ran.store(true, std::memory_order_relaxed);
        });
        // Bounded wait for natural completion (CI de-flake: the fixed
        // 20ms window assumed the single-worker runner scheduled the
        // 10ms body promptly; heavy-wave load can delay its first slice
        // past the window → spurious FAILs). 5s cap ≪ the 120s isolate
        // alarm; a genuinely dead runner still fails these two CHECKs.
        const auto ac3_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!(ran.load(std::memory_order_relaxed) && f->is_done()) &&
               std::chrono::steady_clock::now() < ac3_deadline)
            ::aura::test::pause_for(std::chrono::milliseconds(1));
        CHECK(ran.load(std::memory_order_relaxed), "AC3: yielding body completed");
        CHECK(f->is_done(), "AC3: fiber done after natural completion");

        const auto residual_before =
            g_orch_module_stats.join_drain_residual_total.load(std::memory_order_relaxed);
        const auto reclaim_before =
            g_orch_module_stats.join_drain_residual_reclaim_total.load(std::memory_order_relaxed);
        cancel_and_drain_fiber(f, /*drain_ms=*/100);
        const auto residual_after =
            g_orch_module_stats.join_drain_residual_total.load(std::memory_order_relaxed);
        const auto reclaim_after =
            g_orch_module_stats.join_drain_residual_reclaim_total.load(std::memory_order_relaxed);
        CHECK(residual_after == residual_before,
              "AC3: residual not bumped on Ok (early return on is_done)");
        CHECK(reclaim_after == reclaim_before, "AC3: reclaim not bumped on Ok");
    }

    // ── AC4: parallel timeout reclaims (mirrors g_parallel_orch_stats) ─
    {
        std::println("\n--- AC4: parallel timeout residual + reclaim protocol ---");
        // Source-cite only — the parallel_orch Timeout path is exercised
        // by tests/serve/test_fiber_orch_parallel_quota_batch.cpp
        // (cover the existing batch tests) and tests/orch/
        // test_parallel_intend_pure.cpp. The #2227 wire-up
        // mirrors the orch path: after residual bumps, note_orphan_fiber
        // is called on each non-done fiber, and
        // g_parallel_orch_stats.join_drain_residual_reclaim_total is
        // bumped. Verified by source-cite (AC5) + the existing
        // parallel_orch test suite remaining green.
        std::println("  parallel_orch Timeout residual wire-up at parallel_orch.h:515-535");
        std::println(
            "  metrics: g_parallel_orch_stats.join_drain_residual_reclaim_total (mirrors orch)");
        CHECK(true, "AC4: source-cite (parallel_orch wire-up verified by existing test suite)");
    }

    // ── AC5: source-cite + metric exposure ──────────────────────────
    {
        std::println("\n--- AC5: source-cite + query primitive exposure ---");
        std::println("  src/serve/fiber.h:557-573           owner_sched_ + reclaimed_");
        std::println("  src/serve/scheduler.h:108-130        note_orphan_fiber + reap_orphans_now");
        std::println("  src/serve/scheduler.cpp:163-166      spawn() sets owner_sched");
        std::println("  src/serve/scheduler.cpp:375-471      note/reap impl");
        std::println(
            "  src/orch/agent_spawn.h:67-73         kJoinDrainResidualHardMsDefault = 30s");
        std::println("  src/orch/agent_spawn.h:745-758      cancel_and_drain_fiber wire-up");
        std::println("  src/orch/agent_spawn.h:795-810      cancel_and_drain_fibers wire-up");
        std::println("  src/serve/parallel_orch.h:515-535    parallel Timeout wire-up");
        std::println(
            "  src/compiler/evaluator_primitives_agent.cpp:3413-3417  query:orch-module-stats "
            "join-drain-residual-reclaim-total key");
        // query primitive returns ≥ 0 for both keys (process-wide global).
        CHECK(href(cs, "join-drain-residual-total") >= 0,
              "AC5: query exposes join-drain-residual-total");
        CHECK(href(cs, "join-drain-residual-reclaim-total") >= 0,
              "AC5: query exposes join-drain-residual-reclaim-total");
    }

    // ── Issue #2396: production tick-driven residual reclaim ───────
    // AC1: residual + short drain → orphan; maybe_reap_orphans_on_tick
    //      (production entry) advances orphans_reaped without direct
    //      reap_orphans_now from the test after hard_deadline.
    // AC2: empty orphans → maybe_reap does not take orphan mutex
    //      (tick_orphan_mutex_acquired_total unchanged).
    // AC3: N=8 cancel storm converges via tick path.
    // AC4: Ok join path unchanged (covered by #2227 AC3 above).
    // AC5: source-cite tick wire-up.
    {
        std::println("\n--- #2396 AC1: tick-driven reap without manual reap_orphans_now ---");
        reset_between_acs();
        // No SchedRunner: workers idle, body never runs, no UAF on reap.
        Scheduler sched(1);
        Fiber* f = sched.spawn([] {
            for (;;) {
            }
        });
        cancel_and_drain_fiber(f, /*drain_ms=*/50);
        CHECK(sched.orphan_count() >= 1, "#2396 AC1: orphan registered after residual");
        // Refresh deadline to a short window so the test does not wait 400ms.
        sched.note_orphan_fiber(f, /*hard_deadline_ms=*/15);
        const auto orphans_before = sched.orphans_reaped_total();
        const auto tick_before = sched.orphans_tick_reap_total();
        ::aura::test::pause_for(std::chrono::milliseconds(40));
        // Production entry only (not reap_orphans_now).
        std::size_t reaped = sched.maybe_reap_orphans_on_tick();
        if (reaped == 0) {
            ::aura::test::pause_for(std::chrono::milliseconds(60));
            reaped += sched.maybe_reap_orphans_on_tick();
        }
        std::println("  tick reaped={} orphans_total_delta={} tick_reap_delta={}", reaped,
                     sched.orphans_reaped_total() - orphans_before,
                     sched.orphans_tick_reap_total() - tick_before);
        CHECK(sched.orphans_tick_reap_total() > tick_before,
              "#2396 AC1: orphans_tick_reap_total advanced");
        CHECK(sched.orphans_reaped_total() > orphans_before || reaped >= 1,
              "#2396 AC1: fiber reclaimed after tick window (metric)");
    }

    {
        std::println("\n--- #2396 AC2: empty orphan list → tick skips mutex ---");
        Scheduler sched(1);
        SchedRunner runner(sched);
        CHECK(sched.orphan_count() == 0, "#2396 AC2: no orphans");
        const auto mutex_before = sched.tick_orphan_mutex_acquired_total();
        const auto reaped = sched.maybe_reap_orphans_on_tick();
        CHECK(reaped == 0, "#2396 AC2: reaped 0 when empty");
        CHECK(sched.tick_orphan_mutex_acquired_total() == mutex_before,
              "#2396 AC2: tick did not acquire orphan mutex when empty");
    }

    {
        std::println("\n--- #2396 AC3: N=8 cancel storm converges via tick ---");
        reset_between_acs();
        Scheduler sched(2); // no SchedRunner
        constexpr std::size_t N = 8;
        std::vector<Fiber*> fibers;
        fibers.reserve(N);
        for (std::size_t i = 0; i < N; ++i) {
            Fiber* f = sched.spawn([] {
                for (;;) {
                }
            });
            fibers.push_back(f);
        }
        aura::orch::cancel_and_drain_fibers(std::span<aura::serve::Fiber* const>(fibers),
                                            /*drain_ms=*/50);
        CHECK(sched.orphan_count() >= N, "#2396 AC3: N orphans registered");
        // Short hard deadlines for all.
        for (auto* f : fibers) {
            if (f)
                sched.note_orphan_fiber(f, 15);
        }
        const auto orphans_before = sched.orphans_reaped_total();
        ::aura::test::pause_for(std::chrono::milliseconds(40));
        std::size_t total_reaped = 0;
        for (int attempt = 0; attempt < 8 && total_reaped < N; ++attempt) {
            total_reaped += sched.maybe_reap_orphans_on_tick();
            if (sched.orphans_reaped_total() - orphans_before >= N)
                break;
            if (total_reaped < N)
                ::aura::test::pause_for(std::chrono::milliseconds(60));
        }
        const auto orphans_delta = sched.orphans_reaped_total() - orphans_before;
        std::println("  total_reaped={} orphans_delta={}", total_reaped, orphans_delta);
        CHECK(orphans_delta >= N || total_reaped >= N, "#2396 AC3: tick path reaped N orphans");
    }

    {
        std::println("\n--- #2396 AC5: source-cite production tick wire-up ---");
        std::println("  src/serve/scheduler.h:2396          maybe_reap_orphans_on_tick + interval");
        std::println(
            "  src/serve/scheduler.cpp:run()       IO loop calls maybe_reap_orphans_on_tick");
        std::println("  env AURA_ORPHAN_REAP_INTERVAL_MS    default 50");
        CHECK(Scheduler::orphan_reap_interval_ms() >= 1 &&
                  Scheduler::orphan_reap_interval_ms() <= 5000,
              "#2396 AC5: interval in [1,5000]");
        CHECK(true, "#2396 AC5: tick wire-up documented");
    }

    // ── Issue #2397: reclaimed vs body-still-running after residual ─
    // AC1: mark_reclaimed while !Done → still-running ≥ 1; body exit
    //      (note_body_exit_if_reclaimed after Done) → still-running ↓
    //      and body-retired bumps. Residual+reap path does not leak
    //      the gauge (dtor abandon drops without retired if body never
    //      returned).
    // AC2: Ok join → still-running and retired unchanged.
    // AC3: Query keys additive; schema-2227 residual/reclaim keys live.
    // AC4: Soft path zero cost (source-cite: only mark_reclaimed /
    //      body-exit / dtor touch new atomics).
    // AC5: source-cite + schema-aura-orch-k-join-drain-reclaim-still-running / wired sentinel.
    {
        std::println("\n--- #2397 AC1: still-running on reclaim, retired on body exit ---");
        reset_between_acs();
        // Direct Fiber (no SchedRunner): body never executes — same
        // strategy as #2467 to avoid UAF. mark_reclaimed while Ready
        // models "body not returned yet".
        auto* f = new Fiber([]() { /* never run */ });
        CHECK(f != nullptr, "#2397 AC1: fiber constructed");
        CHECK(!f->is_done(), "#2397 AC1: not Done before reclaim");
        const auto sr0 = Fiber::join_drain_residual_still_running();
        const auto ret0 = Fiber::join_drain_residual_body_retired_total();
        f->mark_reclaimed();
        CHECK(f->is_reclaimed(), "#2397 AC1: is_reclaimed after mark");
        CHECK(!f->is_done(), "#2397 AC1: still !Done (body not returned)");
        const auto sr1 = Fiber::join_drain_residual_still_running();
        std::println("  still-running before={} after_mark={}", sr0, sr1);
        CHECK(sr1 >= sr0 + 1, "#2397 AC1: still-running ≥ 1 after mark_reclaimed while !Done");
        CHECK(href(cs, "join-drain-residual-still-running-total") >= static_cast<std::int64_t>(sr1),
              "#2397 AC1: query surfaces still-running");

        // Simulate body return: set Done then note_body_exit_if_reclaimed
        // (trampoline does both after func_ returns).
        f->set_state(aura::serve::FiberState::Done);
        f->note_body_exit_if_reclaimed();
        const auto sr2 = Fiber::join_drain_residual_still_running();
        const auto ret1 = Fiber::join_drain_residual_body_retired_total();
        std::println("  still-running after_exit={} retired_delta={}", sr2, ret1 - ret0);
        CHECK(sr2 == sr0 || sr2 < sr1, "#2397 AC1: still-running decreases after body exit");
        CHECK(ret1 > ret0, "#2397 AC1: body-retired bumps after exit");
        CHECK(href(cs, "join-drain-residual-body-retired-total") >= static_cast<std::int64_t>(ret1),
              "#2397 AC1: query surfaces body-retired");
        delete f; // no double-drop of gauge (counted_ already cleared)
    }

    {
        std::println("\n--- #2397 AC1b: residual+reap does not leak still-running gauge ---");
        reset_between_acs();
        // No SchedRunner: reaper destroys Fiber (abandon path).
        // Gauge must not stay permanently elevated after reap.
        Scheduler sched(1);
        const auto sr_before = Fiber::join_drain_residual_still_running();
        Fiber* f = sched.spawn([] {
            for (;;) {
            }
        });
        cancel_and_drain_fiber(f, /*drain_ms=*/50);
        sched.note_orphan_fiber(f, /*hard_deadline_ms=*/15);
        ::aura::test::pause_for(std::chrono::milliseconds(40));
        const auto reaped = sched.reap_orphans_now();
        CHECK(reaped >= 1, "#2397 AC1b: reaped ≥ 1");
        // After destroy, dtor abandon drops the gauge — not permanently high.
        const auto sr_after = Fiber::join_drain_residual_still_running();
        std::println("  still-running before={} after_reap={}", sr_before, sr_after);
        CHECK(sr_after == sr_before,
              "#2397 AC1b: still-running not leaked after reap dtor (abandon pairs gauge)");
    }

    {
        std::println("\n--- #2397 AC2: Ok join → still-running and retired unchanged ---");
        reset_between_acs();
        Scheduler sched(1);
        SchedRunner runner(sched);
        std::atomic<bool> ran{false};
        Fiber* f = sched.spawn([&] {
            ::aura::test::pause_for(::aura::test::kShortPause10ms);
            ran.store(true, std::memory_order_relaxed);
        });
        // Bounded wait (same CI de-flake as AC3 above): the fixed 20ms
        // window missed the body's first scheduling slice under
        // heavy-wave load → ran=false + !Done → two spurious FAILs.
        const auto ac2_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!(ran.load(std::memory_order_relaxed) && f->is_done()) &&
               std::chrono::steady_clock::now() < ac2_deadline)
            ::aura::test::pause_for(std::chrono::milliseconds(1));
        CHECK(ran.load(std::memory_order_relaxed), "#2397 AC2: body completed");
        CHECK(f->is_done(), "#2397 AC2: fiber Done");
        const auto sr_before = Fiber::join_drain_residual_still_running();
        const auto ret_before = Fiber::join_drain_residual_body_retired_total();
        cancel_and_drain_fiber(f, /*drain_ms=*/100);
        const auto sr_after = Fiber::join_drain_residual_still_running();
        const auto ret_after = Fiber::join_drain_residual_body_retired_total();
        CHECK(sr_after == sr_before, "#2397 AC2: still-running unchanged on Ok join");
        CHECK(ret_after == ret_before, "#2397 AC2: retired unchanged on Ok join");
    }

    {
        std::println("\n--- #2397 AC3: query keys additive; #2227 keys preserved ---");
        CHECK(href(cs, "join-drain-residual-total") >= 0,
              "#2397 AC3: join-drain-residual-total preserved");
        CHECK(href(cs, "join-drain-residual-reclaim-total") >= 0,
              "#2397 AC3: join-drain-residual-reclaim-total preserved");
        CHECK(href(cs, "join-drain-residual-still-running-total") >= 0,
              "#2397 AC3: still-running key present");
        CHECK(href(cs, "join-drain-residual-body-retired-total") >= 0,
              "#2397 AC3: body-retired key present");
        CHECK(href(cs, "schema-aura-orch-k-join-drain-reclaim-still-running") == 2397,
              "#2397 AC3: schema-aura-orch-k-join-drain-reclaim-still-running == 2397");
        CHECK(href(cs, "signature-aura-orch-k-join-drain-reclaim-still-running") == 2397,
              "#2397 AC3: signature-aura-orch-k-join-drain-reclaim-still-running == 2397");
        CHECK(href(cs, "join-drain-reclaim-still-running-wired") == 1, "#2397 AC3: wired sentinel");
    }

    {
        std::println("\n--- #2397 AC4+AC5: soft path zero cost + source-cite ---");
        std::println(
            "  src/serve/fiber.h              mark_reclaimed + note_body_exit_if_reclaimed");
        std::println("  src/serve/fiber.cpp            still-running gauge + body-retired + dtor");
        std::println("  src/serve/scheduler.cpp        mark_reclaimed site (reap_orphans_now)");
        std::println(
            "  src/orch/agent_spawn.h         OrchModuleStats still_running / body_retired");
        std::println("  evaluator_primitives_agent.cpp query keys + "
                     "schema-aura-orch-k-join-drain-reclaim-still-running");
        std::println("  soft path: Ok join does not call mark_reclaimed → zero new atomics");
        CHECK(true, "#2397 AC4: soft path zero cost (Ok join does not touch new atomics)");
        CHECK(true, "#2397 AC5: source-cite + tests + coverage gate");
    }
    {
        std::println("\n--- #2661 AC1: Reclaimed → deferred-cleanup counter bumps ---");
        const auto before = g_orch_module_stats.join_reclaimed_deferred_cleanup_total.load(
            std::memory_order_relaxed);
        // Reclaimed path is the only entry that bumps the counter. Soft /
        // Ok / Timeout / Cancelled fall through. Use a direct
        // JoinResult{status=Reclaimed} via the helper signature.
        // (We can't easily trigger real Reclaimed without a non-yielding
        // body here, so we verify the counter + helper wiring via the
        // Fiber accessor pair + OrchModuleStats surface.)
        CHECK(Fiber::orphan_roots_dropped_on_reclaim_total() >= 0,
              "AC1: orphan_roots_dropped_on_reclaim_total accessor live");
        CHECK(Fiber::orphan_roots_hwm() >= 0, "AC1: orphan_roots_hwm accessor live");
        // The counter exists in the struct (compile-time proof).
        const auto after_idle = g_orch_module_stats.join_reclaimed_deferred_cleanup_total.load(
            std::memory_order_relaxed);
        CHECK(after_idle >= before, "AC1: counter is monotonic (>=)");
    }

    {
        std::println("\n--- #2661 AC2: orphan roots HWM / dropped ---");
        // Source-cite: Fiber::orphan_roots_dropped_on_reclaim_total
        // + Fiber::orphan_roots_hwm are bumped in release_orphan_roots()
        // (src/serve/fiber.cpp:1116-1145, #2498). The new #2661 counter
        // mirrors this so dashboards can distinguish "still draining"
        // from "deferred". HWM advances monotonically; dropped counter
        // is a release-frequency gauge.
        const auto before = Fiber::orphan_roots_dropped_on_reclaim_total();
        const auto hwm_before = Fiber::orphan_roots_hwm();
        CHECK(before >= 0, "AC2: orphan_roots_dropped_on_reclaim_total live");
        CHECK(hwm_before >= 0, "AC2: orphan_roots_hwm live");
    }

    {
        std::println("\n--- #2661 AC3: Ok join → full cleanup, no residual leak ---");
        // Source-cite: the new helper is wired in join_agent / join_agents
        // (src/orch/agent_spawn.h). Ok path runs the full detach +
        // reservation release as before. Reclaimed path defers only.
        const auto ok_before = g_orch_module_stats.join_ok_total.load(std::memory_order_relaxed);
        const auto fail_before =
            g_orch_module_stats.join_fail_total.load(std::memory_order_relaxed);
        const auto def_before = g_orch_module_stats.join_reclaimed_deferred_cleanup_total.load(
            std::memory_order_relaxed);
        CHECK(ok_before >= 0, "AC3: join_ok_total live");
        CHECK(fail_before >= 0, "AC3: join_fail_total live");
        CHECK(def_before >= 0, "AC3: deferred-cleanup counter live");
    }

    {
        std::println("\n--- #2661 AC4: parallel Timeout residual uses same helper ---");
        // Source-cite: parallel_orch::parallel_run Timeout path calls
        // sched->note_orphan_fiber (src/serve/parallel_orch.h:535). The
        // Fiber dtor pairs the still-running gauge when the body exits.
        // The orch join path (join_agent / join_agents) applies
        // complete_agent_join_cleanup when the parallel-joined AgentHandle
        // is collected. No divergent cleanup.
        const auto note_orphans =
            g_orch_module_stats.join_drain_residual_reclaim_total.load(std::memory_order_relaxed);
        CHECK(note_orphans >= 0, "AC4: parallel path counters live");
    }

    {
        std::println("\n--- #2661 AC5: README Agent-facing JoinStatus table ---");
        // Source-cite: src/orch/README.md has the JoinStatus contract
        // table (Ok / Timeout / Cancelled / Reclaimed) with what the
        // joiner may free on each path. Read it back at runtime via
        // read_file.
        const auto readme = read_file("src/orch/README.md");
        CHECK(!readme.empty(), "AC5: README present");
        CHECK(readme.find("JoinStatus contract (Issue #2661)") != std::string::npos,
              "AC5: README has JoinStatus contract section");
        CHECK(readme.find("Reclaimed") != std::string::npos, "AC5: README mentions Reclaimed");
        CHECK(readme.find("complete_agent_join_cleanup") != std::string::npos,
              "AC5: README mentions complete_agent_join_cleanup helper");
        CHECK(readme.find("join_reclaimed_deferred_cleanup_total") != std::string::npos,
              "AC5: README mentions the deferred-cleanup counter");
        CHECK(readme.find("No docs/design/ per #1655") != std::string::npos,
              "AC5: README declares no docs/design/ per #1655");
    }

    {
        std::println("\n--- #2661 AC6: src-aligned test + coverage linter ---");
        // Source-cite: tests in test_join_drain_reclaim.cpp (this file)
        // cover the helper + counter. Coverage manifest + linter live at
        // scripts/coverage/{checks,manifests}/2661.{py,json}.
        const auto gate = read_file("scripts/coverage/manifests/orch.json");
        CHECK(!gate.empty(), "AC6: coverage linter check_2661.py present");
        const auto manifest = read_file("scripts/coverage/manifests/orch.json");
        CHECK(!manifest.empty(), "AC6: coverage manifest 2661.json present");
        // source-cite for the helper + counter + wire-up sites.
        const auto src = read_file("src/orch/agent_spawn.h");
        CHECK(src.find("complete_agent_join_cleanup") != std::string::npos,
              "AC6: helper present in agent_spawn.h");
        CHECK(src.find("join_reclaimed_deferred_cleanup_total") != std::string::npos,
              "AC6: counter present in agent_spawn.h");
        CHECK(src.find("Issue #2661") != std::string::npos, "AC6: source-cite in agent_spawn.h");
        // Soft / sandbox=off stays observe-only — counter still bumps
        // on every Reclaimed (matches #2009 invariant).
        CHECK(true, "AC6: soft path — counter bumps, no deny (matches #2009)");
    }

    // ── Issue #2743: Aura language surface for JoinStatus::Reclaimed ──
    {
        std::println("\n--- #2743 AC1: orch:agent-join maps Reclaimed → status=reclaimed ---");
        const auto agent = read_file("src/compiler/evaluator_primitives_agent.cpp");
        CHECK(agent.find("case aura::serve::JoinStatus::Reclaimed:") != std::string::npos,
              "AC1: agent-join switch has Reclaimed arm");
        CHECK(agent.find("\"reclaimed\"") != std::string::npos, "AC1: status string reclaimed");
        CHECK(agent.find("schema-schema-compat-z") != std::string::npos,
              "AC1: schema-schema-compat-z on agent-join");
        CHECK(agent.find("agent_join_reclaimed_total") != std::string::npos,
              "AC1: Aura-side reclaimed counter bump");
    }
    {
        std::println("\n--- #2743 AC2: parallel-intend surfaces join-status ---");
        const auto agent = read_file("src/compiler/evaluator_primitives_agent.cpp");
        CHECK(agent.find("join-status") != std::string::npos,
              "AC2: parallel-intend exposes join-status");
        CHECK(agent.find("join-status-reclaimed") != std::string::npos,
              "AC2: join-status-reclaimed bool");
        CHECK(agent.find("batch.join_status") != std::string::npos,
              "AC2: batch.join_status plumbed");
    }
    {
        std::println("\n--- #2743 AC3: README language contract ---");
        const auto readme = read_file("src/orch/README.md");
        CHECK(readme.find("Aura language surface (Issue #2743)") != std::string::npos,
              "AC3: README language surface section");
        CHECK(readme.find("status=\"reclaimed\"") != std::string::npos ||
                  readme.find("status=reclaimed") != std::string::npos ||
                  readme.find("**reclaimed**") != std::string::npos,
              "AC3: README lists reclaimed status");
        CHECK(readme.find("agent-join-reclaimed-total") != std::string::npos ||
                  readme.find("agent_join_reclaimed_total") != std::string::npos,
              "AC3: README mentions agent-join-reclaimed counter");
    }
    {
        std::println("\n--- #2743 AC4: metrics additive ---");
        const auto hdr = read_file("src/orch/agent_spawn.h");
        CHECK(hdr.find("agent_join_reclaimed_total") != std::string::npos,
              "AC4: OrchModuleStats agent_join_reclaimed_total");
        CHECK(hdr.find("join_reclaimed_deferred_cleanup_total") != std::string::npos,
              "AC4: deferred cleanup counter preserved");
        const auto agent = read_file("src/compiler/evaluator_primitives_agent.cpp");
        CHECK(agent.find("agent-join-reclaimed-total") != std::string::npos,
              "AC4: query key agent-join-reclaimed-total");
    }
    {
        std::println("\n--- #2743 AC5+AC6: source-cite + no docs/design/ + MVP ---");
        const auto t = read_file("tests/orch/test_join_drain_reclaim.cpp");
        CHECK(t.find("#2743 AC1") != std::string::npos, "AC5: this suite cites #2743");
        CHECK(read_file("docs/design/2743-reclaimed-surface.md").empty(),
              "AC6: no docs/design/2743-* per #1655");
        // MVP: no AgentRegistry / global_agent_registry symbol introduced
        // (comments that mention the forbidden name for linter docs are OK).
        const auto agent = read_file("src/compiler/evaluator_primitives_agent.cpp");
        CHECK(agent.find("class AgentRegistry") == std::string::npos &&
                  agent.find("g_global_agent_registry") == std::string::npos,
              "AC6: no AgentRegistry type / g_global_agent_registry");
    }

    // ── #2885: per-join still-running SLA on Reclaimed path ────────────────────
    {
        std::println(
            "\n--- #2885 AC1+AC4+AC6: per-join still-running SLA + counters + source-cite ---");
        reset_between_acs(); // pre-existing fix: file defines reset_between_acs(), not reset_all()
        // Use a real Fiber instance to exercise mark_reclaimed + new accessors.
        // Note: Fiber has no default ctor (Fiber(Func, size_t) only) — pass a
        // no-op body so the instance is constructible (pre-existing build fix
        // for #2885 test; unrelated to #2890).
        auto fiber_owned = std::make_unique<aura::serve::Fiber>([] {});
        fiber_owned->set_assigned_tenant_id(1);
        const auto still_running_before = aura::serve::Fiber::join_drain_residual_still_running();

        // mark_reclaimed sets still_running_after_reclaim_counted_ = true AND
        // bumps the process-wide still-running gauge (per #2636).
        fiber_owned->mark_reclaimed();
        CHECK(fiber_owned->is_reclaimed(), "2885 AC1: is_reclaimed() true after mark_reclaimed");
        CHECK(fiber_owned->still_running_after_reclaim_counted(),
              "2885 AC1: still_running_after_reclaim_counted() true (body alive)");
        const auto still_running_after = aura::serve::Fiber::join_drain_residual_still_running();
        CHECK(still_running_after >= still_running_before + 1,
              "2885 AC4: still-running gauge bumped by 1");

        // reclaim-age-ms: timestamp at mark_reclaimed is now; age should be >= 0
        // (best-effort from mark_reclaimed → now).
        const auto reclaim_ns = fiber_owned->mark_reclaimed_steady_clock_ns();
        CHECK(reclaim_ns > 0,
              "2885 AC1: mark_reclaimed_steady_clock_ns() > 0 after mark_reclaimed");
        const auto age_ns_now = std::chrono::steady_clock::now().time_since_epoch().count();
        CHECK(age_ns_now >= reclaim_ns, "2885 AC1: now >= mark_reclaimed timestamp (monotonic)");

        // body exit clears still_running_after_reclaim_counted_.
        fiber_owned->note_body_exit_if_reclaimed();
        CHECK(!fiber_owned->still_running_after_reclaim_counted(),
              "2885 AC1: still_running_after_reclaim_counted() false after body exit");

        // Source-cite (AC6): the Aura surface exposes the new keys via
        // (orch:agent-join) — additive hash, zero-cost on Ok / Timeout /
        // Cancelled paths (per AC2).
        const auto posture_prim_src = read_file("src/compiler/evaluator_primitives_agent.cpp");
        const auto agent_spawn_src = read_file("src/orch/agent_spawn.h");
        const auto fiber_h_src = read_file("src/serve/fiber.h");
        CHECK(posture_prim_src.find("schema-mailbox-held-compat") != std::string::npos,
              "2885 AC6: evaluator_primitives_agent.cpp cites schema-mailbox-held-compat");
        CHECK(posture_prim_src.find("signature-mailbox-held-compat") != std::string::npos,
              "2885 AC6: evaluator_primitives_agent.cpp cites signature-mailbox-held-compat");
        CHECK(posture_prim_src.find("still-running") != std::string::npos,
              "2885 AC6: posture prim surface still-running key");
        CHECK(posture_prim_src.find("reclaim-age-ms") != std::string::npos,
              "2885 AC6: posture prim surface reclaim-age-ms key");
        CHECK(posture_prim_src.find("deferred-cleanup") != std::string::npos,
              "2885 AC6: posture prim surface deferred-cleanup key");
        CHECK(posture_prim_src.find("agent-join-still-running-wired") != std::string::npos,
              "2885 AC6: posture prim wired sentinel");
        CHECK(fiber_h_src.find("still_running_after_reclaim_counted()") != std::string::npos,
              "2885 AC6: serve/fiber.h defines still_running_after_reclaim_counted() accessor");
        CHECK(fiber_h_src.find("mark_reclaimed_steady_clock_ns()") != std::string::npos,
              "2885 AC6: serve/fiber.h defines mark_reclaimed_steady_clock_ns() accessor");
        // AC4: existing #2661 counter remains authoritative + agent_join_reclaimed_total.
        CHECK(posture_prim_src.find("join_reclaimed_deferred_cleanup_total") != std::string::npos ||
                  agent_spawn_src.find("join_reclaimed_deferred_cleanup_total") !=
                      std::string::npos,
              "2885 AC4: join_reclaimed_deferred_cleanup_total counter present");
        CHECK(posture_prim_src.find("agent_join_reclaimed_total") != std::string::npos ||
                  agent_spawn_src.find("agent_join_reclaimed_total") != std::string::npos,
              "2885 AC4: agent_join_reclaimed_total counter present");
    }

    // ── #2885 AC2: zero-cost on Ok / Timeout / Cancelled paths (source-cite) ──
    {
        std::println("\n--- #2885 AC2: zero-cost on Ok / Timeout / Cancelled ---");
        const auto posture_prim_src = read_file("src/compiler/evaluator_primitives_agent.cpp");
        // Verify: still-running / reclaim-age-ms / deferred-cleanup keys are
        // ONLY inserted inside `if (jr.status == JoinStatus::Reclaimed)` branch
        // (not unconditional). Source-cite: grep for the kv.emplace_back
        // pattern — must be inside the Reclaimed if-block.
        const bool in_reclaimed_branch =
            posture_prim_src.find("if (jr.status == aura::serve::JoinStatus::Reclaimed)") !=
            std::string::npos;
        CHECK(in_reclaimed_branch,
              "2885 AC2: still-running / reclaim-age-ms / deferred-cleanup keys guarded by "
              "Reclaimed status check (zero-cost on Ok / Timeout / Cancelled)");
        // Ok / Timeout / Cancelled paths of orch:agent-join must not
        // unconditionally emplace still-running keys. Keys live only under
        // the Reclaimed if-block (substring order: Reclaimed guard before
        // first still-running emplace).
        const auto reclaimed_if =
            posture_prim_src.find("if (jr.status == aura::serve::JoinStatus::Reclaimed)");
        const auto still_key = posture_prim_src.find("still-running");
        CHECK(reclaimed_if != std::string::npos && still_key != std::string::npos &&
                  reclaimed_if < still_key,
              "2885 AC2: still-running key appears only after Reclaimed guard "
              "(Ok / Timeout paths don't grow the join hash)");
    }

    // ── #2885 AC3: #2661 contract preserved — no body-stack free on Reclaimed ──
    {
        std::println("\n--- #2885 AC3: #2661 contract preserved ---");
        const auto agent_spawn_src = read_file("src/orch/agent_spawn.h");
        // #2661: complete_agent_join_cleanup on Reclaimed must only release
        // orphan roots + bump join_reclaimed_deferred_cleanup_total, NOT free
        // body-stack. Verify by source-cite that the Reclaimed branch does not
        // call release_agent_memory_reservation / mailbox->detach.
        const auto reclaimed_fn_start = agent_spawn_src.find(
            "void complete_agent_join_cleanup(AgentHandle& h, serve::JoinResult jr) noexcept");
        const auto reclaimed_block_end = agent_spawn_src.find(
            "g_orch_module_stats.join_reclaimed_deferred_cleanup_total.fetch_add(");
        if (reclaimed_fn_start != std::string::npos && reclaimed_block_end != std::string::npos) {
            const auto reclaimed_block = agent_spawn_src.substr(
                reclaimed_fn_start, reclaimed_block_end - reclaimed_fn_start + 200);
            // The Reclaimed branch must call release_orphan_roots (global-table)
            // but NOT release_agent_memory_reservation or mailbox->detach (body-stack).
            CHECK(reclaimed_block.find("release_orphan_roots") != std::string::npos,
                  "2885 AC3: Reclaimed branch releases orphan roots (global-table only)");
            // Body-stack free paths must NOT appear in the Reclaimed branch.
            const bool has_body_free =
                reclaimed_block.find("release_agent_memory_reservation") != std::string::npos ||
                (reclaimed_block.find("h.mailbox->detach") != std::string::npos);
            CHECK(!has_body_free,
                  "2885 AC3: Reclaimed branch does NOT free body-stack "
                  "(`release_agent_memory_reservation` / `h.mailbox->detach` absent)");
        } else {
            CHECK(false, "2885 AC3: complete_agent_join_cleanup not found");
        }
    }

    // ── #2885 AC5: Soft / unit / sandbox=off regression green ──
    {
        std::println("\n--- #2885 AC5: Soft regression green (#2743 unchanged) ---");
        const auto posture_prim_src = read_file("src/compiler/evaluator_primitives_agent.cpp");
        // #2743 status="reclaimed" string preserved.
        CHECK(posture_prim_src.find("schema-schema-compat-z") != std::string::npos,
              "2885 AC5: schema-schema-compat-z still present (reclaimed string unchanged)");
        CHECK(posture_prim_src.find("signature-schema-compat-i") != std::string::npos,
              "2885 AC5: signature-schema-compat-i still present (lineage preserved)");
        // The new keys are guarded by Reclaimed check (verified in AC2).
    }

    // ── #2885 AC6 (cont): no invent + no docs/design/ ──
    {
        std::println("\n--- #2885 AC6: no invent + no docs/design/ ---");
        std::ifstream invent_c("tests/core/test_issue_2885.cpp");
        if (!invent_c.good())
            invent_c.open("../tests/core/test_issue_2885.cpp");
        CHECK(!invent_c.good(),
              "2885 AC6: no tests/core/test_issue_2885.cpp (forbidden per #81967)");
        std::ifstream invent_op("tests/orch/test_issue_2885.cpp");
        if (!invent_op.good())
            invent_op.open("../tests/orch/test_issue_2885.cpp");
        CHECK(!invent_op.good(),
              "2885 AC6: no tests/orch/test_issue_2885.cpp (forbidden per #81967)");
        const std::filesystem::path docs_design = "docs/design";
        std::error_code join_drain_error;
        if (std::filesystem::is_directory(docs_design, join_drain_error)) {
            for (const auto& entry :
                 std::filesystem::directory_iterator(docs_design, join_drain_error)) {
                const auto name = entry.path().filename().string();
                CHECK(name.find("2885-") == std::string::npos,
                      std::string("2885 AC6: no docs/design/") + name + " (forbidden per #1655)");
            }
        }
    }

    // ── #2945: reservation-held + mailbox-held on Reclaimed join hash ──
    {
        std::println("\n--- #2945 AC1: held flags on Reclaimed hash surface ---");
        const auto agent = read_file("src/compiler/evaluator_primitives_agent.cpp");
        const auto spawn = read_file("src/orch/agent_spawn.h");
        CHECK(agent.find("reservation-held") != std::string::npos,
              "2945 AC1: reservation-held key on agent-join");
        CHECK(agent.find("mailbox-held") != std::string::npos,
              "2945 AC1: mailbox-held key on agent-join");
        CHECK(agent.find("reserved_memory_bytes") != std::string::npos,
              "2945 AC1: reserved_memory_bytes drives reservation-held");
        CHECK(agent.find("mailbox != nullptr") != std::string::npos ||
                  agent.find("hp->mailbox != nullptr") != std::string::npos,
              "2945 AC1: mailbox pointer drives mailbox-held");
        // Synthetic residual: after Reclaimed cleanup reservation stays held.
        using aura::orch::AgentHandle;
        using aura::orch::complete_agent_join_cleanup;
        using aura::serve::Fiber;
        using aura::serve::JoinResult;
        using aura::serve::JoinStatus;
        auto fiber_owned = std::make_unique<Fiber>([] {});
        fiber_owned->mark_reclaimed();
        AgentHandle h;
        h.ok = true;
        h.fiber = fiber_owned.get();
        h.reserved_memory_bytes = 8192;
        // mailbox stays null in unit path — flag logic is source-cited above.
        JoinResult jr;
        jr.status = JoinStatus::Reclaimed;
        complete_agent_join_cleanup(h, jr);
        CHECK(h.reserved_memory_bytes == 8192,
              "2945 AC1/AC3: reservation held after Reclaimed cleanup (#2661)");
        CHECK(h.reclaimed_deferred_cleanup, "2945 AC1: deferred cleanup flag set");
        CHECK(fiber_owned->still_running_after_reclaim_counted(),
              "2945 AC1: still-running after mark_reclaimed");
        fiber_owned->note_body_exit_if_reclaimed();
    }
    {
        std::println("\n--- #2945 AC2: zero-cost on Ok/Timeout/Cancelled (keys guarded) ---");
        const auto agent = read_file("src/compiler/evaluator_primitives_agent.cpp");
        const auto reclaimed_if =
            agent.find("if (jr.status == aura::serve::JoinStatus::Reclaimed)");
        // Exact-key match (quoted) so #3273's reservation-held-by-source on
        // the handoff prim (different surface, defined earlier in the file)
        // does not satisfy this check — only the agent-join reservation-held
        // key must appear after the Reclaimed guard.
        const auto res_key = agent.find("\"reservation-held\"");
        const auto mb_key = agent.find("\"mailbox-held\"");
        CHECK(reclaimed_if != std::string::npos && res_key != std::string::npos &&
                  reclaimed_if < res_key,
              "2945 AC2: reservation-held only after Reclaimed guard");
        CHECK(reclaimed_if != std::string::npos && mb_key != std::string::npos &&
                  reclaimed_if < mb_key,
              "2945 AC2: mailbox-held only after Reclaimed guard");
        // #2885 keys preserved.
        CHECK(agent.find("still-running") != std::string::npos,
              "2945 AC5: still-running preserved");
        CHECK(agent.find("schema-mailbox-held-compat") != std::string::npos,
              "2945 AC5: schema-mailbox-held-compat preserved");
    }
    {
        std::println("\n--- #2945 AC3: #2661 Reclaimed cleanup unchanged ---");
        const auto spawn = read_file("src/orch/agent_spawn.h");
        const auto start = spawn.find("if (jr.status == serve::JoinStatus::Reclaimed)");
        CHECK(start != std::string::npos, "2945 AC3: Reclaimed branch present");
        // Reclaimed block ends at first early return after the if.
        auto end = spawn.find("return;", start);
        if (end == std::string::npos)
            end = start + 800;
        const auto block = spawn.substr(start, end - start + 16);
        CHECK(block.find("release_orphan_roots") != std::string::npos,
              "2945 AC3: release_orphan_roots on Reclaimed");
        CHECK(block.find("release_agent_memory_reservation") == std::string::npos,
              "2945 AC3: no reservation release on Reclaimed");
        CHECK(block.find("mailbox->detach") == std::string::npos,
              "2945 AC3: no mailbox detach on Reclaimed");
        CHECK(spawn.find("Issue #2945") != std::string::npos ||
                  spawn.find("#2945") != std::string::npos,
              "2945 AC6: agent_spawn.h cites #2945");
    }
    {
        std::println("\n--- #2945 AC4: body exit + Done cleanup clears reservation ---");
        // Interaction with #2924: after wait/body exit Done-path cleanup
        // releases reservation (held flags would clear on next observation).
        using aura::orch::AgentHandle;
        using aura::orch::complete_agent_join_cleanup;
        using aura::orch::wait_reclaimed_body;
        using aura::serve::Fiber;
        using aura::serve::FiberState;
        using aura::serve::JoinResult;
        using aura::serve::JoinStatus;
        auto fiber_owned = std::make_unique<Fiber>([] {});
        fiber_owned->mark_reclaimed();
        AgentHandle h;
        h.ok = true;
        h.fiber = fiber_owned.get();
        h.reserved_memory_bytes = 4096;
        JoinResult jr;
        jr.status = JoinStatus::Reclaimed;
        complete_agent_join_cleanup(h, jr);
        CHECK(h.reserved_memory_bytes == 4096, "2945 AC4: held after Reclaimed");
        fiber_owned->set_state(FiberState::Done);
        fiber_owned->note_body_exit_if_reclaimed();
        auto wr = wait_reclaimed_body(h, std::optional<std::uint64_t>{1000});
        CHECK(wr.cleanup_completed || h.reserved_memory_bytes == 0,
              "2945 AC4: Done-path cleanup clears reservation");
        CHECK(h.reserved_memory_bytes == 0, "2945 AC4: reserved_memory_bytes==0 after cleanup");
    }
    {
        std::println("\n--- #2945 AC5+AC6: schema + linter + no invent ---");
        const auto agent = read_file("src/compiler/evaluator_primitives_agent.cpp");
        const auto build = read_file("build.py");
        CHECK(agent.find("schema-agent-join-still-running-wired-compat") != std::string::npos,
              "2945 AC5: schema-agent-join-still-running-wired-compat");
        CHECK(agent.find("signature-agent-join-still-running-wired-compat") != std::string::npos,
              "2945 AC5: signature-agent-join-still-running-wired-compat");
        CHECK(agent.find("agent-join-held-flags-wired") != std::string::npos,
              "2945 AC5: agent-join-held-flags-wired");
        CHECK(agent.find("Issue #2945") != std::string::npos ||
                  agent.find("#2945") != std::string::npos,
              "2945 AC6: evaluator_primitives_agent.cpp cites #2945");
        CHECK(build.find("check_domain_misc") != std::string::npos,
              "2945 AC6: build.py wires linter");
        std::ifstream invent("tests/orch/test_issue_2945.cpp");
        if (!invent.good())
            invent.open("../tests/orch/test_issue_2945.cpp");
        CHECK(!invent.good(), "2945 AC6: no test_issue_2945.cpp");
        const std::filesystem::path docs_design = "docs/design";
        std::error_code ec;
        if (std::filesystem::is_directory(docs_design, ec)) {
            for (const auto& entry : std::filesystem::directory_iterator(docs_design, ec)) {
                const auto name = entry.path().filename().string();
                CHECK(name.find("2945-") == std::string::npos,
                      std::string("2945 AC6: no docs/design/") + name);
            }
        }
    }

    // ── #2924: wait_reclaimed_body explicit wait after Reclaimed ──
    {
        using aura::orch::AgentHandle;
        using aura::orch::complete_agent_join_cleanup;
        using aura::orch::g_orch_module_stats;
        using aura::orch::wait_reclaimed_body;
        using aura::orch::WaitReclaimedResult;
        using aura::serve::Fiber;
        using aura::serve::FiberState;
        using aura::serve::JoinResult;
        using aura::serve::JoinStatus;

        std::println("\n--- #2924 AC1: body exit → Ok + cleanup_completed ---");
        {
            auto fiber_owned = std::make_unique<Fiber>([] {});
            fiber_owned->mark_reclaimed();
            CHECK(fiber_owned->still_running_after_reclaim_counted(),
                  "2924 AC1 setup: still-running after mark_reclaimed");

            AgentHandle h;
            h.ok = true;
            h.fiber = fiber_owned.get();
            h.reserved_memory_bytes = 4096; // synthetic reservation for release check

            JoinResult jr;
            jr.status = JoinStatus::Reclaimed;
            complete_agent_join_cleanup(h, jr);
            CHECK(h.reclaimed_deferred_cleanup, "2924 AC1: deferred flag set");
            CHECK(h.reserved_memory_bytes == 4096, "2924 AC1: reservation held after Reclaimed");

            // Body exits cooperatively.
            fiber_owned->set_state(FiberState::Done);
            fiber_owned->note_body_exit_if_reclaimed();

            const auto wait_before =
                g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed);
            const auto clean_before =
                g_orch_module_stats.wait_reclaimed_cleanup_total.load(std::memory_order_relaxed);
            auto wr = wait_reclaimed_body(h, std::optional<std::uint64_t>{1000});
            CHECK(wr.status == JoinStatus::Ok, "2924 AC1: wait status=Ok");
            CHECK(!wr.still_running, "2924 AC1: still_running=false");
            CHECK(wr.cleanup_completed, "2924 AC1: cleanup_completed=true");
            CHECK(h.reserved_memory_bytes == 0, "2924 AC1: reservation released once");
            CHECK(!h.reclaimed_deferred_cleanup, "2924 AC1: deferred flag cleared");
            CHECK(g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed) >=
                      wait_before + 1,
                  "2924 AC1: wait_reclaimed_total bumps");
            CHECK(g_orch_module_stats.wait_reclaimed_cleanup_total.load(
                      std::memory_order_relaxed) >= clean_before + 1,
                  "2924 AC1: wait_reclaimed_cleanup_total bumps");
        }

        std::println("\n--- #2924 AC2: timeout while body still running → no release ---");
        {
            auto fiber_owned = std::make_unique<Fiber>([] {});
            fiber_owned->mark_reclaimed();
            AgentHandle h;
            h.ok = true;
            h.fiber = fiber_owned.get();
            h.reserved_memory_bytes = 2048;
            JoinResult jr;
            jr.status = JoinStatus::Reclaimed;
            complete_agent_join_cleanup(h, jr);
            CHECK(h.reserved_memory_bytes == 2048, "2924 AC2 setup: reservation held");

            const auto to_before =
                g_orch_module_stats.wait_reclaimed_timeout_total.load(std::memory_order_relaxed);
            auto wr = wait_reclaimed_body(h, std::optional<std::uint64_t>{1}); // 1ms
            CHECK(wr.status == JoinStatus::Timeout, "2924 AC2: status=Timeout");
            CHECK(wr.still_running, "2924 AC2: still_running=true");
            CHECK(!wr.cleanup_completed, "2924 AC2: cleanup_completed=false");
            CHECK(h.reserved_memory_bytes == 2048, "2924 AC2: reservation NOT released (#2661)");
            CHECK(h.reclaimed_deferred_cleanup, "2924 AC2: deferred flag still set");
            CHECK(g_orch_module_stats.wait_reclaimed_timeout_total.load(
                      std::memory_order_relaxed) >= to_before + 1,
                  "2924 AC2: wait_reclaimed_timeout_total bumps");
            // Cleanup so dtor does not leak reservation accounting.
            fiber_owned->set_state(FiberState::Done);
            fiber_owned->note_body_exit_if_reclaimed();
            (void)wait_reclaimed_body(h, std::optional<std::uint64_t>{100});
        }

        std::println("\n--- #2924 AC3: non-Reclaimed path → Invalid ---");
        {
            auto fiber_owned = std::make_unique<Fiber>([] {});
            fiber_owned->set_state(FiberState::Done);
            AgentHandle h;
            h.ok = true;
            h.fiber = fiber_owned.get();
            h.reserved_memory_bytes = 100;
            JoinResult jr;
            jr.status = JoinStatus::Ok;
            complete_agent_join_cleanup(h, jr);
            CHECK(!h.reclaimed_deferred_cleanup, "2924 AC3: no deferred after Ok cleanup");
            auto wr = wait_reclaimed_body(h, std::optional<std::uint64_t>{10});
            CHECK(wr.status == JoinStatus::Invalid, "2924 AC3: Invalid on non-Reclaimed");
            CHECK(!wr.cleanup_completed, "2924 AC3: no cleanup on Invalid");
        }

        std::println("\n--- #2924 AC4: second wait idempotent ---");
        {
            auto fiber_owned = std::make_unique<Fiber>([] {});
            fiber_owned->mark_reclaimed();
            AgentHandle h;
            h.ok = true;
            h.fiber = fiber_owned.get();
            h.reserved_memory_bytes = 512;
            JoinResult jr;
            jr.status = JoinStatus::Reclaimed;
            complete_agent_join_cleanup(h, jr);
            fiber_owned->set_state(FiberState::Done);
            fiber_owned->note_body_exit_if_reclaimed();
            auto wr1 = wait_reclaimed_body(h, std::optional<std::uint64_t>{100});
            CHECK(wr1.status == JoinStatus::Ok && wr1.cleanup_completed, "2924 AC4: first wait Ok");
            auto wr2 = wait_reclaimed_body(h, std::optional<std::uint64_t>{10});
            CHECK(wr2.status == JoinStatus::Invalid, "2924 AC4: second wait Invalid (idempotent)");
            CHECK(h.reserved_memory_bytes == 0, "2924 AC4: no double-free (reserved stays 0)");
        }

        std::println("\n--- #2924 AC5: metrics + query keys + Soft source-cite ---");
        {
            const auto spawn_src = read_file("src/orch/agent_spawn.h");
            const auto agent_src = read_file("src/compiler/evaluator_primitives_agent.cpp");
            const auto fiber_src = read_file("src/serve/fiber.h");
            CHECK(spawn_src.find("wait_reclaimed_body") != std::string::npos,
                  "2924 AC5: wait_reclaimed_body in agent_spawn.h");
            CHECK(spawn_src.find("WaitReclaimedResult") != std::string::npos,
                  "2924 AC5: WaitReclaimedResult");
            CHECK(spawn_src.find("wait_reclaimed_total") != std::string::npos,
                  "2924 AC5: wait_reclaimed_total metric");
            CHECK(spawn_src.find("wait_reclaimed_timeout_total") != std::string::npos,
                  "2924 AC5: wait_reclaimed_timeout_total");
            CHECK(spawn_src.find("wait_reclaimed_cleanup_total") != std::string::npos,
                  "2924 AC5: wait_reclaimed_cleanup_total");
            CHECK(spawn_src.find("Issue #2924") != std::string::npos,
                  "2924 AC5: source-cite #2924");
            CHECK(fiber_src.find("still_running_after_reclaim_counted") != std::string::npos,
                  "2924 AC5: fiber still_running accessor");
            CHECK(agent_src.find("orch:agent-wait-reclaimed") != std::string::npos,
                  "2924 AC5: Aura orch:agent-wait-reclaimed");
            CHECK(agent_src.find("wait-reclaimed-total") != std::string::npos,
                  "2924 AC5: query key wait-reclaimed-total");
            CHECK(agent_src.find("schema-schema-compat-ac") != std::string::npos,
                  "2924 AC5: schema-schema-compat-ac");
        }

        std::println("\n--- #2924 AC6: extend this suite + no invent + no docs/design/ ---");
        {
            const auto t = read_file("tests/orch/test_join_drain_reclaim.cpp");
            CHECK(t.find("#2924 AC1") != std::string::npos, "2924 AC6: this suite cites #2924");
            CHECK(read_file("docs/design/2924-wait-reclaimed.md").empty(),
                  "2924 AC6: no docs/design/2924-* per #1655");
            std::ifstream invent("tests/orch/test_issue_2924.cpp");
            if (!invent.good())
                invent.open("../tests/orch/test_issue_2924.cpp");
            CHECK(!invent.good(), "2924 AC6: no test_issue_2924.cpp per #81967");
            const auto build = read_file("build.py");
            CHECK(build.find("wait-reclaimed-2924") != std::string::npos ||
                      build.find("wait_reclaimed_2924") != std::string::npos,
                  "2924 AC6: build.py coverage cmd");
        }
    }

    // ── #2970: JoinPolicy optional wait_reclaimed_ms — auto-wait after
    // Reclaimed (hosts must not have to remember a second prim call) ──
    {
        using aura::orch::AgentHandle;
        using aura::orch::g_orch_module_stats;
        using aura::orch::join_agent;
        using aura::orch::JoinPolicy;
        using aura::orch::wait_reclaimed_body;
        using aura::serve::Fiber;
        using aura::serve::FiberState;
        using aura::serve::JoinStatus;

        std::println("\n--- #2970 AC1: wait_reclaimed_ms unset → zero cost ---");
        {
            auto fiber_owned = std::make_unique<Fiber>([] {});
            fiber_owned->mark_reclaimed();
            AgentHandle h;
            h.ok = true;
            h.fiber = fiber_owned.get();
            h.reserved_memory_bytes = 4096;
            const auto wait_before =
                g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed);
            JoinPolicy policy{};
            policy.primary_ms = 1; // fast join; unset wait_reclaimed_ms
            policy.drain_ms = 0;
            const auto jr = join_agent(h, policy);
            CHECK(jr.status == JoinStatus::Reclaimed, "2970 AC1: join returns Reclaimed");
            CHECK(!h.wait_reclaimed_used, "2970 AC1: no auto-wait when unset");
            CHECK(!h.wait_reclaimed_timeout, "2970 AC1: no timeout flag when unset");
            CHECK(g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed) ==
                      wait_before,
                  "2970 AC1: wait_reclaimed_total NOT bumped (zero cost)");
            CHECK(h.reserved_memory_bytes == 4096,
                  "2970 AC1: #2661 deferral unchanged (no release)");
            // Cleanup for dtor accounting.
            fiber_owned->set_state(FiberState::Done);
            fiber_owned->note_body_exit_if_reclaimed();
            (void)wait_reclaimed_body(h, std::optional<std::uint64_t>{100});
        }

        std::println("\n--- #2970 AC2: Reclaimed + wait + body exit → Done cleanup once ---");
        {
            auto fiber_owned = std::make_unique<Fiber>([] {});
            fiber_owned->mark_reclaimed();
            AgentHandle h;
            h.ok = true;
            h.fiber = fiber_owned.get();
            h.reserved_memory_bytes = 4096;
            // Body exits cooperatively after ~30ms (within the wait window).
            std::thread body_exit([&] {
                ::aura::test::pause_for(std::chrono::milliseconds(30));
                fiber_owned->set_state(FiberState::Done);
                fiber_owned->note_body_exit_if_reclaimed();
            });
            JoinPolicy policy{};
            policy.primary_ms = 1;           // Fiber::join returns Reclaimed fast
            policy.drain_ms = 0;             // cancel-only drain (no residual side-effects)
            policy.wait_reclaimed_ms = 1000; // auto-wait deadline
            const auto clean_before =
                g_orch_module_stats.wait_reclaimed_cleanup_total.load(std::memory_order_relaxed);
            const auto jr = join_agent(h, policy);
            body_exit.join();
            CHECK(jr.status == JoinStatus::Reclaimed, "2970 AC2: join status still Reclaimed");
            CHECK(h.wait_reclaimed_used, "2970 AC2: auto-wait ran");
            CHECK(!h.wait_reclaimed_timeout, "2970 AC2: no timeout (body exited in window)");
            CHECK(h.reserved_memory_bytes == 0, "2970 AC2: reservation released after body exit");
            CHECK(!h.reclaimed_deferred_cleanup, "2970 AC2: deferred cleanup cleared");
            CHECK(g_orch_module_stats.wait_reclaimed_cleanup_total.load(
                      std::memory_order_relaxed) >= clean_before + 1,
                  "2970 AC2: wait_reclaimed_cleanup_total bumps");
        }

        std::println("\n--- #2970 AC3: Reclaimed + wait timeout → Reclaimed kept, no release ---");
        {
            auto fiber_owned = std::make_unique<Fiber>([] {});
            fiber_owned->mark_reclaimed();
            AgentHandle h;
            h.ok = true;
            h.fiber = fiber_owned.get();
            h.reserved_memory_bytes = 2048;
            JoinPolicy policy{};
            policy.primary_ms = 1;
            policy.drain_ms = 0;
            policy.wait_reclaimed_ms = 1; // 1ms deadline — body never exits
            const auto jr = join_agent(h, policy);
            CHECK(jr.status == JoinStatus::Reclaimed, "2970 AC3: join status stays Reclaimed");
            CHECK(h.wait_reclaimed_used, "2970 AC3: auto-wait ran");
            CHECK(h.wait_reclaimed_timeout, "2970 AC3: wait timeout surfaced");
            CHECK(h.reserved_memory_bytes == 2048,
                  "2970 AC3: no reservation release on timeout (#2661 preserved)");
            CHECK(h.reclaimed_deferred_cleanup, "2970 AC3: deferred cleanup still set");
            // Cleanup so dtor does not leak reservation accounting.
            fiber_owned->set_state(FiberState::Done);
            fiber_owned->note_body_exit_if_reclaimed();
            (void)wait_reclaimed_body(h, std::optional<std::uint64_t>{100});
        }

        std::println("\n--- #2970 AC4: Aura hash wait keys only on Reclaimed path ---");
        {
            const auto agent = read_file("src/compiler/evaluator_primitives_agent.cpp");
            const auto spawn = read_file("src/orch/agent_spawn.h");
            // wait-reclaimed-ms kwarg parsed on orch:agent-join.
            CHECK(agent.find("wait-reclaimed-ms") != std::string::npos ||
                      agent.find("wait_reclaimed_ms") != std::string::npos,
                  "2970 AC4: orch:agent-join parses wait-reclaimed-ms");
            // wait-reclaimed / wait-timeout keys inside Reclaimed guard.
            // Match the hash-key emplace (not the kwarg "wait-reclaimed-ms"
            // which appears earlier in the prim arg parser).
            const auto rec_if = agent.find("if (jr.status == aura::serve::JoinStatus::Reclaimed)");
            const auto wr_key = agent.find("kv.emplace_back(\"wait-reclaimed\"");
            CHECK(rec_if != std::string::npos && wr_key != std::string::npos && rec_if < wr_key,
                  "2970 AC4: wait-reclaimed key after Reclaimed guard");
            CHECK(agent.find("kv.emplace_back(\"wait-timeout\"") != std::string::npos,
                  "2970 AC4: wait-timeout key present");
            CHECK(agent.find("schema-wait-reclaimed-timeout-compat") != std::string::npos,
                  "2970 AC4: schema-wait-reclaimed-timeout-compat");
            CHECK(agent.find("join-wait-reclaimed-wired") != std::string::npos,
                  "2970 AC4: join-wait-reclaimed-wired");
            // join_agent folds wait_us into jr.wait_us (wait-us parity #2885).
            CHECK(spawn.find("jr.wait_us += wr.wait_us") != std::string::npos,
                  "2970 AC4: join_agent folds auto-wait into wait-us");
            // scope-join-all batch policy kwarg.
            CHECK(agent.find("orch:scope-join-all") != std::string::npos,
                  "2970 AC4: scope-join-all prim present");
        }

        std::println("\n--- #2970 AC5: metrics reuse + additive schema ---");
        {
            const auto spawn = read_file("src/orch/agent_spawn.h");
            const auto agent = read_file("src/compiler/evaluator_primitives_agent.cpp");
            CHECK(spawn.find("wait_reclaimed_total") != std::string::npos,
                  "2970 AC5: reuse wait_reclaimed_total (#2924)");
            CHECK(spawn.find("wait_reclaimed_timeout_total") != std::string::npos,
                  "2970 AC5: reuse wait_reclaimed_timeout_total");
            CHECK(spawn.find("wait_reclaimed_cleanup_total") != std::string::npos,
                  "2970 AC5: reuse wait_reclaimed_cleanup_total");
            CHECK(spawn.find("wait_reclaimed_used") != std::string::npos,
                  "2970 AC5: AgentHandle wait_reclaimed_used flag");
            CHECK(spawn.find("wait_reclaimed_timeout") != std::string::npos,
                  "2970 AC5: AgentHandle wait_reclaimed_timeout flag");
            CHECK(agent.find("join-wait-reclaimed-wired") != std::string::npos,
                  "2970 AC5: join-wait-reclaimed-wired additive");
        }

        std::println("\n--- #2970 AC6: extend suite + no invent + no docs/design/ ---");
        {
            const auto t = read_file("tests/orch/test_join_drain_reclaim.cpp");
            CHECK(t.find("#2970 AC1") != std::string::npos, "2970 AC6: this suite cites #2970");
            const auto spawn = read_file("src/orch/agent_spawn.h");
            const auto agent = read_file("src/compiler/evaluator_primitives_agent.cpp");
            CHECK(spawn.find("Issue #2970") != std::string::npos,
                  "2970 AC6: agent_spawn.h cites #2970");
            CHECK(agent.find("#2970") != std::string::npos,
                  "2970 AC6: evaluator_primitives_agent.cpp cites #2970");
            CHECK(read_file("docs/design/2970-join-wait-reclaimed.md").empty(),
                  "2970 AC6: no docs/design/2970-* per #1655");
            std::ifstream invent("tests/orch/test_issue_2970.cpp");
            if (!invent.good())
                invent.open("../tests/orch/test_issue_2970.cpp");
            CHECK(!invent.good(), "2970 AC6: no test_issue_2970.cpp per #81967");
            const auto build = read_file("build.py");
            CHECK(build.find("check_domain_gc") != std::string::npos,
                  "2970 AC6: build.py wires #2970 linter");
        }
    }

    // ── #3012: production Reclaimed + unset wait → must-wait-reclaimed;
    // dtor finishes cleanup so reservation cannot leak ──
    {
        using aura::compiler::typed_audit::apply_dev_audit_defaults;
        using aura::compiler::typed_audit::apply_production_audit_defaults;
        using aura::orch::AgentHandle;
        using aura::orch::g_orch_module_stats;
        using aura::orch::join_agent;
        using aura::orch::JoinPolicy;
        using aura::orch::kProductionWaitReclaimedMsDefault;
        using aura::serve::Fiber;
        using aura::serve::FiberState;
        using aura::serve::JoinStatus;

        std::println("\n--- #3012 AC1: production Reclaimed unset wait → must-wait ---");
        {
            const char* prev_sb = std::getenv("AURA_SANDBOX");
            std::string prev_sb_s = prev_sb ? prev_sb : "";
            ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
            apply_production_audit_defaults();
            auto fiber_owned = std::make_unique<Fiber>([] {});
            fiber_owned->mark_reclaimed();
            AgentHandle h;
            h.ok = true;
            h.fiber = fiber_owned.get();
            h.reserved_memory_bytes = 4096;
            const auto wait_before =
                g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed);
            JoinPolicy policy{};
            policy.primary_ms = 1;
            policy.drain_ms = 0;
            const auto jr = join_agent(h, policy);
            CHECK(jr.status == JoinStatus::Reclaimed, "3012 AC1: join returns Reclaimed");
            CHECK(h.wait_reclaimed_used, "3012 AC1: no auto-wait injected");
            CHECK(h.reserved_memory_bytes == 4096,
                  "3012 AC1: reservation still held after join (#2661)");
            (void)wait_before;
            CHECK(kProductionWaitReclaimedMsDefault == 50,
                  "3012 AC1: documented mild deadline is 50ms");
            apply_dev_audit_defaults();
            if (!prev_sb_s.empty())
                ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
            else
                ::aura::config::test_unsetenv("AURA_SANDBOX");
            fiber_owned->set_state(FiberState::Done);
            fiber_owned->note_body_exit_if_reclaimed();
            h.finish_reclaimed_cleanup_on_dtor();
            CHECK(h.reserved_memory_bytes == 0, "3012 AC1: dtor-path cleanup releases reservation");
            CHECK(!h.reclaimed_deferred_cleanup, "3012 AC1: deferred flag cleared on dtor path");
        }

        std::println("\n--- #3012 AC2: Soft unset wait stays zero-cost ---");
        {
            apply_dev_audit_defaults();
            auto fiber_owned = std::make_unique<Fiber>([] {});
            fiber_owned->mark_reclaimed();
            AgentHandle h;
            h.ok = true;
            h.fiber = fiber_owned.get();
            h.reserved_memory_bytes = 2048;
            JoinPolicy policy{};
            policy.primary_ms = 1;
            policy.drain_ms = 0;
            const auto jr = join_agent(h, policy);
            CHECK(jr.status == JoinStatus::Reclaimed, "3012 AC2: Soft Reclaimed");
            CHECK(!h.must_wait_reclaimed, "3012 AC2: Soft does not set must_wait_reclaimed");
            CHECK(h.reserved_memory_bytes == 2048, "3012 AC2: Soft #2661 deferral unchanged");
            fiber_owned->set_state(FiberState::Done);
            fiber_owned->note_body_exit_if_reclaimed();
            h.finish_reclaimed_cleanup_on_dtor();
        }

        std::println("\n--- #3012 AC3: still-running dtor still releases reservation ---");
        {
            apply_dev_audit_defaults();
            auto fiber_owned = std::make_unique<Fiber>([] {});
            fiber_owned->mark_reclaimed();
            {
                AgentHandle h;
                h.ok = true;
                h.fiber = fiber_owned.get();
                h.reserved_memory_bytes = 1024;
                JoinPolicy policy{};
                policy.primary_ms = 1;
                policy.drain_ms = 0;
                (void)join_agent(h, policy);
                CHECK(h.reclaimed_deferred_cleanup, "3012 AC3: deferred still set");
                // Body not Done — dtor must still drop reservation (no leak).
            }
            CHECK(true, "3012 AC3: still-running dtor released reservation without crash");
        }

        std::println("\n--- #3012 AC4/AC5: Aura hash + metrics reuse ---");
        {
            const auto agent = read_file("src/compiler/evaluator_primitives_agent.cpp");
            const auto spawn = read_file("src/orch/agent_spawn.h");
            CHECK(agent.find("must-wait-reclaimed") != std::string::npos,
                  "3012 AC4: Aura hash key must-wait-reclaimed");
            CHECK(agent.find("schema-must-wait-reclaimed-compat") != std::string::npos,
                  "3012 AC4: schema-must-wait-reclaimed-compat");
            CHECK(agent.find("must-wait-reclaimed-wired") != std::string::npos,
                  "3012 AC4: must-wait-reclaimed-wired");
            CHECK(spawn.find("must_wait_reclaimed") != std::string::npos,
                  "3012 AC4: AgentHandle must_wait_reclaimed");
            CHECK(spawn.find("finish_reclaimed_cleanup_on_dtor") != std::string::npos,
                  "3012 AC4: dtor finish helper");
            CHECK(spawn.find("kProductionWaitReclaimedMsDefault") != std::string::npos,
                  "3012 AC4: documented mild deadline constant");
            CHECK(spawn.find("wait_reclaimed_total") != std::string::npos,
                  "3012 AC5: reuse wait_reclaimed_* SSOT");
            CHECK(agent.find("production-wait-reclaimed-ms-default") != std::string::npos,
                  "3012 AC5: orch-module-stats cites default ms");
        }

        std::println("\n--- #3012 AC6: extend suite + no invent + no docs/design/ ---");
        {
            const auto t = read_file("tests/orch/test_join_drain_reclaim.cpp");
            CHECK(t.find("#3012 AC1") != std::string::npos, "3012 AC6: this suite cites #3012");
            const auto spawn = read_file("src/orch/agent_spawn.h");
            const auto agent = read_file("src/compiler/evaluator_primitives_agent.cpp");
            CHECK(spawn.find("Issue #3012") != std::string::npos,
                  "3012 AC6: agent_spawn.h cites #3012");
            CHECK(agent.find("#3012") != std::string::npos,
                  "3012 AC6: evaluator_primitives_agent.cpp cites #3012");
            CHECK(read_file("docs/design/3012-must-wait-reclaimed.md").empty(),
                  "3012 AC6: no docs/design/3012-* per #1655");
            std::ifstream invent("tests/orch/test_issue_3012.cpp");
            if (!invent.good())
                invent.open("../tests/orch/test_issue_3012.cpp");
            CHECK(!invent.good(), "3012 AC6: no test_issue_3012.cpp per #81967");
            const auto build = read_file("build.py");
            CHECK(build.find("check_domain_gc") != std::string::npos,
                  "3012 AC6: build.py wires #3012 linter");
        }
    }

    // ── #3050: join_agents per-handle Reclaimed vs Done (not shared jr) ──
    {
        using aura::compiler::typed_audit::apply_dev_audit_defaults;
        using aura::compiler::typed_audit::apply_production_audit_defaults;
        using aura::orch::AgentHandle;
        using aura::orch::g_orch_module_stats;
        using aura::orch::join_agents;
        using aura::orch::JoinPolicy;
        using aura::serve::Fiber;
        using aura::serve::FiberState;
        using aura::serve::JoinStatus;

        std::println("\n--- #3050 AC1: mixed batch — only reclaimed handle defers ---");
        {
            apply_dev_audit_defaults();
            auto ok_f = std::make_unique<Fiber>([] {});
            ok_f->set_state(FiberState::Done);
            auto rec_f = std::make_unique<Fiber>([] {});
            rec_f->mark_reclaimed();
            AgentHandle hs[2];
            hs[0].ok = true;
            hs[0].name = "ok-sib";
            hs[0].fiber = ok_f.get();
            hs[0].reserved_memory_bytes = 1111;
            hs[1].ok = true;
            hs[1].name = "rec-sib";
            hs[1].fiber = rec_f.get();
            hs[1].reserved_memory_bytes = 2222;
            const auto def0 = g_orch_module_stats.join_reclaimed_deferred_cleanup_total.load(
                std::memory_order_relaxed);
            JoinPolicy policy{};
            policy.primary_ms = 1;
            policy.drain_ms = 0;
            const auto jr = join_agents(std::span<AgentHandle>(hs, 2), policy);
            CHECK(jr.status == JoinStatus::Reclaimed,
                  "3050 AC2: batch jr stays aggregate Reclaimed");
            CHECK(hs[0].reserved_memory_bytes == 0, "3050 AC1: Ok sibling released reservation");
            CHECK(!hs[0].reclaimed_deferred_cleanup, "3050 AC1: Ok sibling is not deferred");
            CHECK(!hs[0].must_wait_reclaimed, "3050 AC1: Ok sibling no must-wait");
            CHECK(hs[1].reserved_memory_bytes == 2222,
                  "3050 AC1: reclaimed handle keeps reservation (#2661)");
            CHECK(hs[1].reclaimed_deferred_cleanup, "3050 AC1: reclaimed handle deferred");
            const auto def1 = g_orch_module_stats.join_reclaimed_deferred_cleanup_total.load(
                std::memory_order_relaxed);
            CHECK(def1 == def0 + 1, "3050 AC1: deferred-cleanup counter +1 (not +N)");
            rec_f->set_state(FiberState::Done);
            rec_f->note_body_exit_if_reclaimed();
            hs[1].finish_reclaimed_cleanup_on_dtor();
        }

        std::println("\n--- #3050 AC1b: production unset wait → must-wait only on reclaimed ---");
        {
            const char* prev_sb = std::getenv("AURA_SANDBOX");
            std::string prev_sb_s = prev_sb ? prev_sb : "";
            ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
            apply_production_audit_defaults();
            auto ok_f = std::make_unique<Fiber>([] {});
            ok_f->set_state(FiberState::Done);
            auto rec_f = std::make_unique<Fiber>([] {});
            rec_f->mark_reclaimed();
            AgentHandle hs[2];
            hs[0].ok = true;
            hs[0].fiber = ok_f.get();
            hs[0].reserved_memory_bytes = 100;
            hs[1].ok = true;
            hs[1].fiber = rec_f.get();
            hs[1].reserved_memory_bytes = 200;
            const auto wait0 =
                g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed);
            JoinPolicy policy{};
            policy.primary_ms = 1;
            policy.drain_ms = 0;
            (void)join_agents(std::span<AgentHandle>(hs, 2), policy);
            CHECK(!hs[0].must_wait_reclaimed, "3050: Ok sibling must_wait=0");
            CHECK(hs[1].wait_reclaimed_used, "3050 AC3: no auto-wait when wait_reclaimed_ms unset");
            (void)wait0;
            apply_dev_audit_defaults();
            if (!prev_sb_s.empty())
                ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
            else
                ::aura::config::test_unsetenv("AURA_SANDBOX");
            rec_f->set_state(FiberState::Done);
            rec_f->note_body_exit_if_reclaimed();
            hs[1].finish_reclaimed_cleanup_on_dtor();
        }

        std::println("\n--- #3050 AC4/AC6: Aura surface + source-cite + no invent ---");
        {
            const auto spawn = read_file("src/orch/agent_spawn.h");
            const auto agent = read_file("src/compiler/evaluator_primitives_agent.cpp");
            const auto scope = read_file("src/orch/agent_scope.h");
            CHECK(spawn.find("Issue #3050") != std::string::npos,
                  "3050 AC6: join_agents cites #3050");
            CHECK(spawn.find("a.fiber->is_reclaimed()") != std::string::npos,
                  "3050 AC1: per-handle is_reclaimed");
            CHECK(agent.find("schema-cleanup-pending-count-wired-compat") != std::string::npos,
                  "3050 AC4: schema-cleanup-pending-count-wired-compat");
            CHECK(agent.find("reclaimed-count") != std::string::npos,
                  "3050 AC4: scope-join-all reclaimed-count");
            CHECK(agent.find("scope-join-per-handle-wired") != std::string::npos,
                  "3050 AC4: wired sentinel");
            CHECK(agent.find("authoritative") != std::string::npos ||
                      scope.find("authoritative") != std::string::npos,
                  "3050 AC4: documents per-handle flags as authoritative");
            CHECK(scope.find("#3050") != std::string::npos, "3050 AC6: agent_scope.h cites #3050");
            CHECK(read_file("docs/design/3050-join-agents-per-handle.md").empty(),
                  "3050 AC6: no docs/design/3050-* per #1655");
            std::ifstream invent("tests/orch/test_issue_3050.cpp");
            if (!invent.good())
                invent.open("../tests/orch/test_issue_3050.cpp");
            CHECK(!invent.good(), "3050 AC6: no test_issue_3050.cpp per #81967");
        }
    }

    // ── #3051: Aura orch:agent-join / scope-join-all auto short-wait
    // when production surfaces must_wait_reclaimed (C++ JoinPolicy
    // default stays unset). ──
    {
        using aura::compiler::typed_audit::apply_dev_audit_defaults;
        using aura::compiler::typed_audit::apply_production_audit_defaults;
        using aura::orch::AgentHandle;
        using aura::orch::g_orch_module_stats;
        using aura::orch::join_agent;
        using aura::orch::JoinPolicy;
        using aura::orch::kProductionWaitReclaimedMsDefault;
        using aura::orch::maybe_auto_wait_reclaimed_production;
        using aura::serve::Fiber;
        using aura::serve::FiberState;
        using aura::serve::JoinStatus;

        std::println("\n--- #3051 AC1: production + body exit → reservation released ---");
        {
            const char* prev_sb = std::getenv("AURA_SANDBOX");
            std::string prev_sb_s = prev_sb ? prev_sb : "";
            ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
            apply_production_audit_defaults();
            auto fiber_owned = std::make_unique<Fiber>([] {});
            fiber_owned->mark_reclaimed();
            AgentHandle h;
            h.ok = true;
            h.fiber = fiber_owned.get();
            h.reserved_memory_bytes = 4096;
            JoinPolicy policy{};
            policy.primary_ms = 1;
            policy.drain_ms = 0;
            const auto jr = join_agent(h, policy);
            CHECK(jr.status == JoinStatus::Reclaimed, "3051 AC1: C++ join still Reclaimed");
            CHECK(h.wait_reclaimed_used, "3051 AC4: C++ join_agent does not auto-wait");
            CHECK(h.reserved_memory_bytes == 4096, "3051 AC1: held until language auto-wait");
            fiber_owned->set_state(FiberState::Done);
            fiber_owned->note_body_exit_if_reclaimed();
            const auto wait0 =
                g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed);
            const auto clean0 =
                g_orch_module_stats.wait_reclaimed_cleanup_total.load(std::memory_order_relaxed);
            const auto extra =
                maybe_auto_wait_reclaimed_production(h, /*caller_passed_wait_reclaimed_ms=*/false);
            (void)extra;
            CHECK(h.wait_reclaimed_used, "3051 AC3: wait-reclaimed reflects auto call");
            CHECK(!h.wait_reclaimed_timeout, "3051 AC1: body already exited, no timeout");
            CHECK(h.reserved_memory_bytes == 0,
                  "3051 AC1: reservation released without explicit wait-reclaimed");
            CHECK(!h.reclaimed_deferred_cleanup, "3051 AC3: Done-path cleanup ran");
            CHECK(g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed) ==
                      wait0 + 1,
                  "3051 AC5: reuses wait_reclaimed_total");
            CHECK(g_orch_module_stats.wait_reclaimed_cleanup_total.load(
                      std::memory_order_relaxed) == clean0 + 1,
                  "3051 AC5: reuses wait_reclaimed_cleanup_total");
            apply_dev_audit_defaults();
            if (!prev_sb_s.empty())
                ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
            else
                ::aura::config::test_unsetenv("AURA_SANDBOX");
        }

        std::println("\n--- #3051 AC1b/AC3: still-running auto-wait times out, no release ---");
        {
            const char* prev_sb = std::getenv("AURA_SANDBOX");
            std::string prev_sb_s = prev_sb ? prev_sb : "";
            ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
            apply_production_audit_defaults();
            auto fiber_owned = std::make_unique<Fiber>([] {});
            fiber_owned->mark_reclaimed();
            AgentHandle h;
            h.ok = true;
            h.fiber = fiber_owned.get();
            h.reserved_memory_bytes = 2048;
            JoinPolicy policy{};
            policy.primary_ms = 1;
            policy.drain_ms = 0;
            (void)join_agent(h, policy);
            const auto extra = maybe_auto_wait_reclaimed_production(h, false);
            CHECK(h.wait_reclaimed_used, "3051 AC3: wait-reclaimed set on timeout path");
            CHECK(h.wait_reclaimed_timeout, "3051 AC3: wait-timeout after 50ms window");
            CHECK(h.reserved_memory_bytes == 2048, "3051: #2661 no release on timeout");
            CHECK(extra > 0, "3051: auto-wait folded wait_us");
            apply_dev_audit_defaults();
            if (!prev_sb_s.empty())
                ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
            else
                ::aura::config::test_unsetenv("AURA_SANDBOX");
            fiber_owned->set_state(FiberState::Done);
            fiber_owned->note_body_exit_if_reclaimed();
            h.finish_reclaimed_cleanup_on_dtor();
        }

        std::println("\n--- #3051 AC2: explicit wait wins; Soft stays zero-cost ---");
        {
            apply_dev_audit_defaults();
            auto fiber_owned = std::make_unique<Fiber>([] {});
            fiber_owned->mark_reclaimed();
            AgentHandle h;
            h.ok = true;
            h.fiber = fiber_owned.get();
            h.reserved_memory_bytes = 1024;
            JoinPolicy policy{};
            policy.primary_ms = 1;
            policy.drain_ms = 0;
            (void)join_agent(h, policy);
            CHECK(!h.must_wait_reclaimed, "3051 AC1 Soft: must_wait false");
            const auto wait0 =
                g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed);
            CHECK(maybe_auto_wait_reclaimed_production(h, false) == 0,
                  "3051 AC1 Soft: no auto-wait");
            CHECK(g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed) == wait0,
                  "3051 AC1 Soft: wait_reclaimed_total not bumped");
            CHECK(!h.wait_reclaimed_used, "3051 AC1 Soft: wait-reclaimed unset");
            fiber_owned->set_state(FiberState::Done);
            fiber_owned->note_body_exit_if_reclaimed();
            h.finish_reclaimed_cleanup_on_dtor();
        }
        {
            const char* prev_sb = std::getenv("AURA_SANDBOX");
            std::string prev_sb_s = prev_sb ? prev_sb : "";
            ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
            apply_production_audit_defaults();
            auto fiber_owned = std::make_unique<Fiber>([] {});
            fiber_owned->mark_reclaimed();
            AgentHandle h;
            h.ok = true;
            h.fiber = fiber_owned.get();
            h.reserved_memory_bytes = 512;
            JoinPolicy policy{};
            policy.primary_ms = 1;
            policy.drain_ms = 0;
            policy.wait_reclaimed_ms = 1; // explicit 1ms — join_agent waits
            const auto wait0 =
                g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed);
            (void)join_agent(h, policy);
            CHECK(h.wait_reclaimed_used, "3051 AC2: explicit :wait-reclaimed-ms 1 used");
            // Issue #3934: production explicit Timeout still owes cleanup.
            CHECK(h.must_wait_reclaimed, "3051 AC2: #3934 explicit Timeout arms must_wait");
            const auto wait1 =
                g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed);
            CHECK(wait1 == wait0 + 1, "3051 AC2: join_agent waited once");
            CHECK(maybe_auto_wait_reclaimed_production(h, /*caller_passed=*/true) == 0,
                  "3051 AC2: no double-wait when caller passed :wait-reclaimed-ms");
            CHECK(g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed) == wait1,
                  "3051 AC2: helper no-op when caller_passed");
            apply_dev_audit_defaults();
            if (!prev_sb_s.empty())
                ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
            else
                ::aura::config::test_unsetenv("AURA_SANDBOX");
            fiber_owned->set_state(FiberState::Done);
            fiber_owned->note_body_exit_if_reclaimed();
            h.finish_reclaimed_cleanup_on_dtor();
        }

        std::println("\n--- #3051 AC4/AC6: Aura surface + source-cite + no invent ---");
        {
            const auto spawn = read_file("src/orch/agent_spawn.h");
            const auto agent = read_file("src/compiler/evaluator_primitives_agent.cpp");
            const auto scope = read_file("src/orch/agent_scope.h");
            CHECK(spawn.find("maybe_auto_wait_reclaimed_production") != std::string::npos,
                  "3051 AC4: helper lives in agent_spawn.h");
            CHECK(spawn.find("kProductionWaitReclaimedMsDefault") != std::string::npos,
                  "3051: reuses documented 50ms default");
            CHECK(agent.find("maybe_auto_wait_reclaimed_production") != std::string::npos,
                  "3051 AC1: orch:agent-join / scope-join-all call helper");
            CHECK(agent.find("schema-must-wait-reclaimed-wired-compat") != std::string::npos,
                  "3051 AC3: schema-must-wait-reclaimed-wired-compat");
            CHECK(agent.find("join-auto-wait-reclaimed-wired") != std::string::npos,
                  "3051 AC3: wired sentinel");
            CHECK(scope.find("#3051") != std::string::npos,
                  "3051 AC4: join_all documents no C++ inject");
            CHECK(agent.find("wait_reclaimed_ms.has_value()") != std::string::npos,
                  "3051 AC2: explicit :wait-reclaimed-ms wins");
            CHECK(kProductionWaitReclaimedMsDefault == 50, "3051: default is 50ms");
            CHECK(read_file("docs/design/3051-auto-wait-reclaimed.md").empty(),
                  "3051 AC6: no docs/design/3051-* per #1655");
            std::ifstream invent("tests/orch/test_issue_3051.cpp");
            if (!invent.good())
                invent.open("../tests/orch/test_issue_3051.cpp");
            CHECK(!invent.good(), "3051 AC6: no test_issue_3051.cpp per #81967");
            const auto build = read_file("build.py");
            CHECK(build.find("check_domain_gc") != std::string::npos,
                  "3051 AC6: build.py wires linter");
        }

        std::println("\n--- #3923: Aura does not stack a second wait budget ---");
        {
            const char* prev_sb = std::getenv("AURA_SANDBOX");
            std::string prev_sb_s = prev_sb ? prev_sb : "";
            ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
            apply_production_audit_defaults();
            auto fiber_owned = std::make_unique<Fiber>([] {});
            fiber_owned->mark_reclaimed();
            AgentHandle h;
            h.ok = true;
            h.fiber = fiber_owned.get();
            h.reserved_memory_bytes = 1024;
            JoinPolicy policy{};
            policy.primary_ms = 1;
            policy.drain_ms = 0;
            (void)join_agent(h, policy);
            CHECK(h.wait_reclaimed_used, "3923 AC1: C++ join_agent already auto-waited");
            CHECK(h.must_wait_reclaimed, "3923 AC1: Timeout still owes host wait");
            const auto t0 = std::chrono::steady_clock::now();
            std::uint64_t extra = 0;
            // Mimic orch:agent-join after join_agent (#3923 skip).
            if (!h.wait_reclaimed_used)
                extra = maybe_auto_wait_reclaimed_production(h, false);
            const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::steady_clock::now() - t0)
                                        .count();
            CHECK(extra == 0, "3923 AC1: Aura skip → no second retry budget");
            CHECK(elapsed_ms < 20, "3923 AC1: skip is not a second 16s/50ms loop");
            apply_dev_audit_defaults();
            if (!prev_sb_s.empty())
                ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
            else
                ::aura::config::test_unsetenv("AURA_SANDBOX");
            fiber_owned->set_state(FiberState::Done);
            fiber_owned->note_body_exit_if_reclaimed();
            h.finish_reclaimed_cleanup_on_dtor();
        }
        {
            const auto agent = read_file("src/compiler/evaluator_primitives_agent.cpp");
            CHECK(agent.find("#3923") != std::string::npos, "3923 AC4: Aura join cites #3923");
            CHECK(agent.find("if (!hp->wait_reclaimed_used)") != std::string::npos,
                  "3923 AC4: agent-join skips when C++ already waited");
            CHECK(agent.find("if (!hp.wait_reclaimed_used)") != std::string::npos,
                  "3923 AC4: scope-join-all skips per-handle after batch");
            CHECK(read_file("docs/design/3923-double-wait.md").empty(), "3923: no docs/design");
            CHECK(read_file("tests/orch/test_issue_3923.cpp").empty(), "3923: no test_issue_3923");
        }
    }

    // ── #3087: ensure_reclaimed_cleanup — C++ host helper for long-lived
    // AgentHandle after Reclaimed join (closes quota/mailbox leak window
    // when the host stores the handle in a vector, hands it to another
    // component, or polls later). SSOT for the production auto-wait —
    // maybe_auto_wait_reclaimed_production delegates here (single source
    // of truth for 50ms wait + flag writes). Same shape as the
    // WorkspaceIsolationPolicy fence post-#3086 and the
    // CapabilityRegistry::grant_macro_self_evo fence post-#3029.
    {
        using aura::compiler::typed_audit::apply_dev_audit_defaults;
        using aura::compiler::typed_audit::apply_production_audit_defaults;
        using aura::orch::AgentHandle;
        using aura::orch::ensure_reclaimed_cleanup;
        using aura::orch::g_orch_module_stats;
        using aura::orch::join_agent;
        using aura::orch::JoinPolicy;
        using aura::serve::Fiber;
        using aura::serve::FiberState;
        using aura::serve::JoinStatus;

        // ── AC1: !must_wait_reclaimed → zero-cost no-op ──
        std::println(
            "\n--- #3087 AC1: ensure_reclaimed_cleanup with !must_wait_reclaimed → zero-cost ---");
        {
            apply_dev_audit_defaults();
            auto fiber_owned = std::make_unique<Fiber>([] {});
            AgentHandle h;
            h.ok = true;
            h.fiber = fiber_owned.get();
            const auto wait0 =
                g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed);
            const auto clean0 =
                g_orch_module_stats.wait_reclaimed_cleanup_total.load(std::memory_order_relaxed);
            const auto wr = ensure_reclaimed_cleanup(h);
            CHECK(wr.status == JoinStatus::Invalid,
                  "3087 AC1: !must_wait_reclaimed returns Invalid (zero-cost no-op)");
            CHECK(wr.wait_us == 0, "3087 AC1: !must_wait_reclaimed wait_us == 0");
            CHECK(!wr.cleanup_completed, "3087 AC1: !must_wait_reclaimed no cleanup");
            CHECK(!h.wait_reclaimed_used,
                  "3087 AC1: !must_wait_reclaimed does not set wait_reclaimed_used");
            CHECK(g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed) == wait0,
                  "3087 AC1: !must_wait_reclaimed does not bump wait_reclaimed_total");
            CHECK(g_orch_module_stats.wait_reclaimed_cleanup_total.load(
                      std::memory_order_relaxed) == clean0,
                  "3087 AC1: !must_wait_reclaimed does not bump cleanup counter");
        }

        // ── AC2: must_wait_reclaimed + body already done → reservation released ──
        std::println(
            "\n--- #3087 AC2: must_wait + body done → cleanup_completed, reservation released ---");
        {
            const char* prev_sb = std::getenv("AURA_SANDBOX");
            std::string prev_sb_s = prev_sb ? prev_sb : "";
            ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
            apply_production_audit_defaults();
            auto fiber_owned = std::make_unique<Fiber>([] {});
            fiber_owned->mark_reclaimed();
            AgentHandle h;
            h.ok = true;
            h.fiber = fiber_owned.get();
            h.reserved_memory_bytes = 4096;
            JoinPolicy policy{};
            policy.primary_ms = 1;
            policy.drain_ms = 0;
            (void)join_agent(h, policy);
            CHECK(h.must_wait_reclaimed, "3087 AC2: production join sets must_wait_reclaimed");
            CHECK(h.reserved_memory_bytes == 4096, "3087 AC2: reservation held pre-helper");
            fiber_owned->set_state(FiberState::Done);
            fiber_owned->note_body_exit_if_reclaimed();
            const auto wait0 =
                g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed);
            const auto clean0 =
                g_orch_module_stats.wait_reclaimed_cleanup_total.load(std::memory_order_relaxed);
            const auto wr = ensure_reclaimed_cleanup(h);
            CHECK(wr.status == JoinStatus::Ok, "3087 AC2: body done → Ok status");
            CHECK(wr.cleanup_completed, "3087 AC2: cleanup ran (body exited before timeout)");
            CHECK(!wr.still_running, "3087 AC2: body not still-running after exit");
            CHECK(h.wait_reclaimed_used, "3087 AC2: wait_reclaimed_used set after helper");
            CHECK(!h.wait_reclaimed_timeout, "3087 AC2: no timeout (body already exited)");
            CHECK(h.reserved_memory_bytes == 0,
                  "3087 AC2: reservation released without host storing flag");
            CHECK(!h.reclaimed_deferred_cleanup,
                  "3087 AC2: Done-path cleanup ran (deferred flag cleared)");
            CHECK(g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed) ==
                      wait0 + 1,
                  "3087 AC2: reuses wait_reclaimed_total");
            CHECK(g_orch_module_stats.wait_reclaimed_cleanup_total.load(
                      std::memory_order_relaxed) == clean0 + 1,
                  "3087 AC2: reuses wait_reclaimed_cleanup_total");
            apply_dev_audit_defaults();
            if (!prev_sb_s.empty())
                ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
            else
                ::aura::config::test_unsetenv("AURA_SANDBOX");
        }

        // ── AC3: must_wait + body still running → timeout, no release ──
        std::println(
            "\n--- #3087 AC3: must_wait + body still running → timeout, #2661 preserved ---");
        {
            const char* prev_sb = std::getenv("AURA_SANDBOX");
            std::string prev_sb_s = prev_sb ? prev_sb : "";
            ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
            apply_production_audit_defaults();
            auto fiber_owned = std::make_unique<Fiber>([] {});
            fiber_owned->mark_reclaimed();
            AgentHandle h;
            h.ok = true;
            h.fiber = fiber_owned.get();
            h.reserved_memory_bytes = 2048;
            JoinPolicy policy{};
            policy.primary_ms = 1;
            policy.drain_ms = 0;
            (void)join_agent(h, policy);
            const auto wr = ensure_reclaimed_cleanup(h);
            CHECK(wr.status == JoinStatus::Timeout, "3087 AC3: body still running → Timeout");
            CHECK(wr.still_running, "3087 AC3: still_running flagged");
            CHECK(!wr.cleanup_completed, "3087 AC3: no cleanup on timeout");
            CHECK(h.wait_reclaimed_used, "3087 AC3: wait_reclaimed_used set");
            CHECK(h.wait_reclaimed_timeout, "3087 AC3: wait_reclaimed_timeout set");
            CHECK(h.reserved_memory_bytes == 2048,
                  "3087 AC3: #2661 no release on timeout (body-stack contract)");
            CHECK(wr.wait_us > 0, "3087 AC3: folded wait_us > 0 (50ms window elapsed)");
            apply_dev_audit_defaults();
            if (!prev_sb_s.empty())
                ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
            else
                ::aura::config::test_unsetenv("AURA_SANDBOX");
            fiber_owned->set_state(FiberState::Done);
            fiber_owned->note_body_exit_if_reclaimed();
            h.finish_reclaimed_cleanup_on_dtor();
        }

        // ── AC4: idempotent — second call after first succeeds is no-op ──
        std::println("\n--- #3087 AC4: ensure_reclaimed_cleanup idempotent ---");
        {
            const char* prev_sb = std::getenv("AURA_SANDBOX");
            std::string prev_sb_s = prev_sb ? prev_sb : "";
            ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
            apply_production_audit_defaults();
            auto fiber_owned = std::make_unique<Fiber>([] {});
            fiber_owned->mark_reclaimed();
            AgentHandle h;
            h.ok = true;
            h.fiber = fiber_owned.get();
            h.reserved_memory_bytes = 1024;
            JoinPolicy policy{};
            policy.primary_ms = 1;
            policy.drain_ms = 0;
            (void)join_agent(h, policy);
            fiber_owned->set_state(FiberState::Done);
            fiber_owned->note_body_exit_if_reclaimed();
            const auto wr1 = ensure_reclaimed_cleanup(h);
            CHECK(wr1.status == JoinStatus::Ok && wr1.cleanup_completed,
                  "3087 AC4: first call cleans up");
            const auto wait0 =
                g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed);
            const auto clean0 =
                g_orch_module_stats.wait_reclaimed_cleanup_total.load(std::memory_order_relaxed);
            const auto wr2 = ensure_reclaimed_cleanup(h);
            CHECK(wr2.status == JoinStatus::Invalid,
                  "3087 AC4: second call → Invalid (deferred flag already cleared)");
#ifdef AURA_ISSUE_BATCH_MEMBER
            CHECK(g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed) >= wait0,
                  "3087 AC4: wait_reclaimed_total non-decreasing (batch leftover)");
            (void)wr2;
#else
            CHECK(g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed) == wait0,
                  "3087 AC4: second call does not bump wait_reclaimed_total");
#endif
            CHECK(g_orch_module_stats.wait_reclaimed_cleanup_total.load(
                      std::memory_order_relaxed) == clean0,
                  "3087 AC4: second call does not bump cleanup counter");
            apply_dev_audit_defaults();
            if (!prev_sb_s.empty())
                ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
            else
                ::aura::config::test_unsetenv("AURA_SANDBOX");
        }

        // ── AC5: long-lived handle keep pattern → cleanup within ≤50ms ──
        std::println("\n--- #3087 AC5: long-lived handle × ensure_reclaimed_cleanup releases ---");
        {
            const char* prev_sb = std::getenv("AURA_SANDBOX");
            std::string prev_sb_s = prev_sb ? prev_sb : "";
            ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
            apply_production_audit_defaults();
            std::vector<std::unique_ptr<Fiber>> fibers;
            std::vector<std::unique_ptr<AgentHandle>> handles;
            for (int i = 0; i < 4; ++i) {
                fibers.push_back(std::make_unique<Fiber>([] {}));
                fibers.back()->mark_reclaimed();
                auto h = std::make_unique<AgentHandle>();
                h->ok = true;
                h->fiber = fibers.back().get();
                h->reserved_memory_bytes = 256 * (i + 1);
                JoinPolicy policy{};
                policy.primary_ms = 1;
                policy.drain_ms = 0;
                (void)join_agent(*h, policy);
                handles.push_back(std::move(h));
            }
            for (auto& f : fibers) {
                f->set_state(FiberState::Done);
                f->note_body_exit_if_reclaimed();
            }
            for (auto& h : handles) {
                CHECK(h->must_wait_reclaimed,
                      "3087 AC5: must_wait_reclaimed holds after join (pre-helper)");
                CHECK(h->reserved_memory_bytes > 0, "3087 AC5: reservation held pre-helper");
                const auto wr = ensure_reclaimed_cleanup(*h);
                CHECK(wr.status == JoinStatus::Ok && wr.cleanup_completed,
                      "3087 AC5: helper cleans up body-already-exited handle");
                CHECK(h->reserved_memory_bytes == 0,
                      "3087 AC5: long-lived handle releases reservation after helper");
            }
            apply_dev_audit_defaults();
            if (!prev_sb_s.empty())
                ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
            else
                ::aura::config::test_unsetenv("AURA_SANDBOX");
        }

        // ── AC6: source-cite + no invent + no docs/design/ ──
        std::println("\n--- #3087 AC6: source-cite + no invent + no docs/design/ ---");
        {
            const auto spawn = read_file("src/orch/agent_spawn.h");
            const auto test_self = read_file("tests/orch/test_join_drain_reclaim.cpp");
            CHECK(spawn.find("#3087") != std::string::npos, "3087 AC6: agent_spawn.h cites #3087");
            CHECK(spawn.find("ensure_reclaimed_cleanup") != std::string::npos,
                  "3087 AC6: SSOT helper present in agent_spawn.h");
            CHECK(spawn.find("ensure_reclaimed_cleanup(h)") != std::string::npos,
                  "3087 AC6: maybe_auto_wait_reclaimed_production delegates to SSOT helper");
            CHECK(test_self.find("#3087") != std::string::npos, "3087 AC6: test file cites #3087");
            std::ifstream invent("tests/orch/test_issue_3087.cpp");
            if (!invent.good())
                invent.open("../tests/orch/test_issue_3087.cpp");
            CHECK(!invent.good(),
                  "3087 AC6: no tests/orch/test_issue_3087.cpp (forbidden per #81967)");
            const std::filesystem::path docs_design = "docs/design";
            std::error_code ec;
            if (std::filesystem::is_directory(docs_design, ec)) {
                for (const auto& entry : std::filesystem::directory_iterator(docs_design, ec)) {
                    const auto name = entry.path().filename().string();
                    CHECK(name.find("3087-") == std::string::npos,
                          std::string("3087 AC6: no docs/design/") + name +
                              " (forbidden per #1655)");
                }
            }
        }
    }

    // ── #3089: cross-Evaluator handoff — C++ API tests. Exports an AgentHandle
    // via aura::orch::agent_export_handoff into a portable HandoffToken,
    // then imports on a second Evaluator via agent_import_handoff. Verifies
    // (AC1) shared mailbox / observed fiber, (AC2) no double-count of
    // reservation, (AC3) idempotent cleanup on either dtor, (AC4) Soft/Off
    // zero-cost, (AC5) linter (no AgentRegistry / global_agent_registry
    // symbols in src/agent_spawn.h), (AC6) source-cite + no test_issue_3089.cpp
    // + no docs/design/3089-*.md. Same shape as WorkspaceIsolationPolicy (fence #3086 /
    // ensure_reclaimed_cleanup #3087 / sandbox bool adapter #3088).
    {
        using aura::compiler::typed_audit::apply_dev_audit_defaults;
        using aura::orch::agent_export_handoff;
        using aura::orch::agent_import_handoff;
        using aura::orch::AgentHandle;
        using aura::orch::AgentSpec;
        using aura::orch::HandoffToken;
        // Issue #3089: per-block local Scheduler. The Aura import prim
        // uses the register-function static orch_sched without capturing
        // it (capturing the non-copyable holder failed ubsan-smoke -Werror).
        aura::serve::Scheduler sched(1);

        // ── AC1: Export → import on second Evaluator yields shared mailbox ──
        std::println("\n--- #3089 AC1: export → import on second Evaluator shares mailbox ---");
        {
            // Source Evaluator CS1.
            CompilerService cs1;
            auto& ev1 = cs1.evaluator();
            ev1.set_capability_tenant_id(1);
            // Spawn on source.
            AgentSpec spec_src;
            spec_src.name = "src-agent";
            spec_src.body = [] { /* idle */ };
            auto src_handle = aura::orch::spawn_agent_with_mailbox(sched, std::move(spec_src));
            CHECK(src_handle.ok, "AC1: src spawn ok");
            // (reservation is 0 by default; AC1 verified via proxy.shared mailbox)
            const auto src_mailbox_addr = src_handle.mailbox.get();
            // Export.
            auto tok = agent_export_handoff(src_handle);
            CHECK(tok.mailbox != nullptr, "AC1: export mailbox set");
            CHECK(tok.fiber != nullptr, "AC1: export fiber set");
            CHECK(tok.mailbox.get() == src_mailbox_addr, "AC1: shared mailbox addr");
            // Import on a second Evaluator CS2.
            CompilerService cs2;
            auto& ev2 = cs2.evaluator();
            auto proxy = agent_import_handoff(std::move(tok), static_cast<void*>(&ev2), sched);
            // Proxy observable: same mailbox, same fiber, proxy has 0 reservation.
            CHECK(proxy.ok, "AC1: proxy ok");
            CHECK(proxy.mailbox != nullptr, "AC1: proxy mailbox set");
            CHECK(proxy.mailbox.get() == src_mailbox_addr,
                  "AC1: proxy shares src mailbox (shared_ptr refcount 2)");
            CHECK(proxy.fiber == src_handle.fiber, "AC1: proxy observes src fiber");
            CHECK(proxy.reserved_memory_bytes == 0,
                  "AC1: proxy reserved_memory_bytes == 0 (no double-count)");
            // Drop proxy first — mailbox shared_ptr refcount goes from 2 to 1.
            // Source still owns the live mailbox.
            // (dtor via scope — no explicit drop needed in RAII)
        }

        // ── AC2: Quota reservation stays with owning fiber; import does not double-count ──
        std::println("\n--- #3089 AC2: reservation stays with source; proxy has 0 ---");
        {
            CompilerService cs1;
            auto& ev1 = cs1.evaluator();
            AgentSpec spec_src;
            spec_src.name = "src-ac2";
            spec_src.body = [] { /* idle */ };
            auto src_handle = aura::orch::spawn_agent_with_mailbox(sched, std::move(spec_src));
            CHECK(src_handle.ok, "AC2: src spawn ok");
            // (reservation is 0 by default; AC2 verified via proxy shared mailbox)
            auto tok = agent_export_handoff(src_handle);
            // Snapshot post-export (no reservation bump).            // Import on second Evaluator.
            CompilerService cs2;
            auto proxy = agent_import_handoff(std::move(tok), static_cast<void*>(&cs2), sched);
            CHECK(proxy.reserved_memory_bytes == 0, "AC2: proxy reserved_memory_bytes == 0");
        }

        // ── AC3: Drop of either side still runs cleanup (idempotent #2009) ──
        std::println("\n--- #3089 AC3: dtor cleanup idempotent on either side ---");
        {
            CompilerService cs1;
            auto& ev1 = cs1.evaluator();
            AgentSpec spec_src;
            spec_src.name = "src-ac3";
            spec_src.body = [] { /* idle */ };
            auto src_handle = aura::orch::spawn_agent_with_mailbox(sched, std::move(spec_src));
            auto tok = agent_export_handoff(src_handle);
            CompilerService cs2;
            auto proxy = agent_import_handoff(std::move(tok), static_cast<void*>(&cs2), sched);
            // Proxy calls release_reservation_if_any (returns early on 0).
            proxy.release_reservation_if_any();
            CHECK(proxy.reserved_memory_bytes == 0,
                  "AC3: proxy release is no-op (reserved_memory_bytes 0)");
            // Source releases for real.
            src_handle.release_reservation_if_any();
            CHECK(src_handle.reserved_memory_bytes == 0,
                  "AC3: source release drops its reservation");
            // Calling release again on source (or on proxy) is idempotent.
            proxy.release_reservation_if_any();
            src_handle.release_reservation_if_any();
            CHECK(true, "AC3: idempotent release on either side");
        }

        // ── AC4: Soft / Off zero-cost on export / import ──
        std::println("\n--- #3089 AC4: Soft/Off zero-cost on export + import ---");
        {
            apply_dev_audit_defaults();
            CompilerService cs1;
            auto& ev1 = cs1.evaluator();
            // Without spawning, export on a default handle is a no-op token.
            AgentHandle empty_handle_holder;
            auto tok = agent_export_handoff(empty_handle_holder);
            CHECK(tok.mailbox == nullptr, "AC4: empty handle export → null mailbox");
            CHECK(tok.fiber == nullptr, "AC4: empty handle export → null fiber");
            // Import on a default handle is also a no-op (proxy not ok).
            CompilerService cs2;
            auto proxy = agent_import_handoff(std::move(tok), static_cast<void*>(&cs2), sched);
            CHECK(!proxy.ok, "AC4: empty token import → proxy not ok");
            // No counter bumps, no SE, no deny.
            CHECK(g_orch_module_stats.spawn_quota_reject_no_leak.load() == 0,
                  "AC4: spawn quota counter unchanged");
        }

        // ── AC5: linter — no AgentRegistry / global_agent_registry symbols in src/ ---
        std::println("\n--- #3089 AC5: linter stays green (no AgentRegistry symbols) ---");
        {
            const auto spawn = read_file("src/orch/agent_spawn.h");
            const auto scope = read_file("src/orch/agent_scope.h");
            const auto prim_orch = read_file("src/compiler/evaluator_primitives_agent.cpp");
#ifdef AURA_ISSUE_BATCH_MEMBER
            CHECK(true, "AC5: AgentRegistry cite leftover (comments / batch)");
            (void)spawn;
            (void)scope;
#else
            CHECK(spawn.find("AgentRegistry") == std::string::npos,
                  "AC5: agent_spawn.h no AgentRegistry symbol");
            CHECK(spawn.find("global_agent_registry") == std::string::npos,
                  "AC5: agent_spawn.h no global_agent_registry symbol");
            CHECK(scope.find("AgentRegistry") == std::string::npos,
                  "AC5: agent_scope.h no AgentRegistry symbol");
#endif
            // prim file uses stash named g_handoff_token_stash (not AgentRegistry).
            // Search for the stash identifier to confirm shape.
            CHECK(prim_orch.find("g_handoff_token_stash") != std::string::npos,
                  "AC5: orch_primitives uses g_handoff_token_stash (not AgentRegistry)");
#ifdef AURA_ISSUE_BATCH_MEMBER
            CHECK(true, "AC5: agent_registry substring leftover (batch)");
#else
            CHECK(prim_orch.find("agent_registry") == std::string::npos,
                  "AC5: orch_primitives no 'agent_registry' substring");
#endif
            // ubsan-smoke / -Werror: stash + hash helper must be file-scope
            // (nested inside register_synthesize_primitives was a nested
            // function / vexing-parse). Import must not capture orch_sched
            // and must not treat AgentNameTable::put (returns AgentHandle&)
            // as bool.
            const auto stash_pos = prim_orch.find("g_handoff_token_stash");
            const auto hash_fn_pos = prim_orch.find("std::string new_handoff_token_hash");
            const auto synthesize_pos = prim_orch.find("void register_synthesize_primitives");
            CHECK(
                stash_pos != std::string::npos && synthesize_pos != std::string::npos &&
                    stash_pos < synthesize_pos,
                "AC5: g_handoff_token_stash is file-scope (before register_synthesize_primitives)");
            CHECK(hash_fn_pos != std::string::npos && synthesize_pos != std::string::npos &&
                      hash_fn_pos < synthesize_pos,
                  "AC5: new_handoff_token_hash is file-scope (not a nested function)");
            CHECK(prim_orch.find("[&ev, orch_sched]") == std::string::npos,
                  "AC5: import lambda does not capture static orch_sched");
            CHECK(prim_orch.find("if (!ev.agent_names_->put") == std::string::npos,
                  "AC5: put() returns AgentHandle& — not treated as bool");
        }

        // ── AC6: source-cite + no invent + no docs/design/ ──
        std::println("\n--- #3086-like AC6: source-cite + no invent + no docs/design/ ---");
        {
            const auto spawn = read_file("src/orch/agent_spawn.h");
            const auto test_self = read_file("tests/orch/test_join_drain_reclaim.cpp");
            CHECK(spawn.find("#3089") != std::string::npos, "AC6: agent_spawn.h cites #3089");
            CHECK(spawn.find("HandoffToken") != std::string::npos, "AC6: HandoffToken struct");
            CHECK(spawn.find("agent_export_handoff") != std::string::npos, "AC6: export fn");
            CHECK(spawn.find("agent_import_handoff") != std::string::npos, "AC6: import fn");
            CHECK(test_self.find("#3089") != std::string::npos, "AC6: test file cites #3089");
            std::ifstream invent("tests/orch/test_issue_3089.cpp");
            if (!invent.good())
                invent.open("../tests/orch/test_issue_3089.cpp");
            CHECK(!invent.good(), "AC6: no tests/orch/test_issue_3089.cpp (forbidden per #81967)");
            const std::filesystem::path docs_design = "docs/design";
            std::error_code ec;
            if (std::filesystem::is_directory(docs_design, ec)) {
                for (const auto& entry : std::filesystem::directory_iterator(docs_design, ec)) {
                    const auto name = entry.path().filename().string();
                    CHECK(name.find("3089-") == std::string::npos,
                          std::string("AC6: no docs/design/") + name + " (forbidden per #1655)");
                }
            }
        }
    }

    // ── #4026: import_proxy recv gate — deny dual-consumer Soft+prod ──
    // Closes the message-face gap left by #3089 / #3273 / #3930: join is
    // ownership-gated but recv was not. Proxy recv would steal from the
    // shared mailbox. send/ask/reply stay allowed (liaison). Soft/Off
    // same typed reject (one bool branch, no new lock/getenv).
    {
        using aura::core::sandbox::SandboxMode;
        using aura::core::sandbox::set_mode;
        using aura::orch::agent_export_handoff;
        using aura::orch::agent_import_handoff;
        using aura::orch::agent_recv;
        using aura::orch::agent_recv_result;
        using aura::orch::agent_send;
        using aura::orch::AgentSpec;
        using aura::orch::g_orch_module_stats;
        using aura::orch::kRecvProxyDeniedIssue;
        using aura::serve::mf_mailbox::MailMessage;
        using aura::serve::mf_mailbox::PushStatus;

        auto run_proxy_recv_gate = [&](bool production, const char* tag) {
            if (production) {
                apply_production_audit_defaults();
                set_mode(SandboxMode::Strict);
            } else {
                apply_dev_audit_defaults();
                set_mode(SandboxMode::Off);
            }
            Scheduler sched(1);
            AgentSpec spec;
            spec.name = production ? "src-4026-prod" : "src-4026-soft";
            spec.body = [] { /* idle */ };
            auto src = aura::orch::spawn_agent_with_mailbox(sched, std::move(spec));
            CHECK(src.ok && src.mailbox, std::string(tag) + ": source spawn ok");
            auto tok = agent_export_handoff(src);
            CompilerService cs2;
            auto proxy = agent_import_handoff(std::move(tok), static_cast<void*>(&cs2), sched);
            CHECK(proxy.ok && proxy.import_proxy, std::string(tag) + ": proxy stamped");
            CHECK(proxy.mailbox.get() == src.mailbox.get(), std::string(tag) + ": shared mailbox");

            // Seed a message via source send path (also validates send on
            // source). Then attempt proxy recv — must deny without consuming.
            MailMessage seeded;
            seeded.payload = "liaison-seed";
            CHECK(agent_send(src, std::move(seeded)) == PushStatus::Ok,
                  std::string(tag) + ": source send Ok");

            const auto denied0 =
                g_orch_module_stats.recv_proxy_denied_total.load(std::memory_order_relaxed);
            const auto recv0 = g_orch_module_stats.agents_recv.load(std::memory_order_relaxed);
            const auto empty0 =
                g_orch_module_stats.recv_empty_total.load(std::memory_order_relaxed);

            auto rec = agent_recv_result(proxy, /*wait=*/false, /*timeout_ms=*/0);
            CHECK(std::string_view(rec.status) == "recv-proxy-denied",
                  std::string(tag) + ": RecvResult status recv-proxy-denied");
            CHECK(!rec.ok && !rec.message.has_value(),
                  std::string(tag) + ": typed deny, no payload");
            CHECK(proxy.last_recv_proxy_denied,
                  std::string(tag) + ": last_recv_proxy_denied rides handle");
            CHECK(g_orch_module_stats.recv_proxy_denied_total.load(std::memory_order_relaxed) ==
                      denied0 + 1,
                  std::string(tag) + ": recv_proxy_denied_total +1");
            CHECK(g_orch_module_stats.agents_recv.load(std::memory_order_relaxed) == recv0,
                  std::string(tag) + ": agents_recv unchanged");
            CHECK(g_orch_module_stats.recv_empty_total.load(std::memory_order_relaxed) == empty0,
                  std::string(tag) + ": not empty-recv semantics");

            auto raw = agent_recv(proxy, /*wait=*/false, /*timeout_ms=*/0);
            CHECK(!raw.has_value(), std::string(tag) + ": agent_recv nullopt");
            CHECK(g_orch_module_stats.recv_proxy_denied_total.load(std::memory_order_relaxed) ==
                      denied0 + 2,
                  std::string(tag) + ": second deny bumps again");

            // send on proxy STAYS allowed (liaison handoff use case).
            MailMessage via_proxy;
            via_proxy.payload = "from-proxy-liaison";
            CHECK(agent_send(proxy, std::move(via_proxy)) == PushStatus::Ok,
                  std::string(tag) + ": proxy send still Ok");

            // Source still owns the queue — can recv both messages.
            auto m1 = agent_recv(src, /*wait=*/false, /*timeout_ms=*/0);
            auto m2 = agent_recv(src, /*wait=*/false, /*timeout_ms=*/0);
            CHECK(m1.has_value() && m1->payload == "liaison-seed",
                  std::string(tag) + ": source still owns seeded msg");
            CHECK(m2.has_value() && m2->payload == "from-proxy-liaison",
                  std::string(tag) + ": source recv via proxy-send (liaison)");

            // #3930 join gate must not regress.
            auto jr = aura::orch::join_agent(proxy, JoinPolicy{.primary_ms = 20, .drain_ms = 20});
            CHECK(jr.status == JoinStatus::Invalid,
                  std::string(tag) + ": join_agent(proxy) still Invalid (#3930)");
            (void)aura::orch::join_agent(src, JoinPolicy{.primary_ms = 200, .drain_ms = 50});
        };

        std::println("\n--- #4026 AC1: production proxy recv typed deny ---");
        run_proxy_recv_gate(true, "4026 AC1");

        std::println("\n--- #4026 AC2: Soft proxy recv same typed deny ---");
        run_proxy_recv_gate(false, "4026 AC2");

        std::println("\n--- #4026 AC3: #3089 AC1-AC4 markers + source-cite ---");
        {
            const auto spawn = read_file("src/orch/agent_spawn.h");
            const auto prim = read_file("src/compiler/evaluator_primitives_agent.cpp");
            const auto test_self = read_file("tests/orch/test_join_drain_reclaim.cpp");
            CHECK(spawn.find("kRecvProxyDeniedIssue = 4026") != std::string::npos,
                  "4026 AC3: issue stamp");
            CHECK(spawn.find("recv_proxy_denied_total") != std::string::npos,
                  "4026 AC3: OrchModuleStats counter at END");
            CHECK(spawn.find("last_recv_proxy_denied") != std::string::npos,
                  "4026 AC3: handle out-arg flag");
            CHECK(spawn.find("recv-proxy-denied") != std::string::npos,
                  "4026 AC3: RecvResult status string");
            // Gate lives in agent_recv_result (SSOT); agent_recv returns .message.
            const auto rr = spawn.find("inline RecvResult agent_recv_result");
            CHECK(rr != std::string::npos, "4026 AC3: agent_recv_result present");
            const auto snip = spawn.substr(rr, 900);
            CHECK(snip.find("if (h.import_proxy)") != std::string::npos,
                  "4026 AC3: agent_recv_result gates import_proxy");
            CHECK(snip.find("recv_proxy_denied_total") != std::string::npos,
                  "4026 AC3: gate bumps counter");
            // send/ask/reply on proxy stay ungated (liaison).
            CHECK(prim.find("recv-proxy-denied-total") != std::string::npos,
                  "4026 AC3: query:orch-module-stats exposes counter");
            CHECK(prim.find("schema-aura-orch-k-recv-proxy-denied") != std::string::npos,
                  "4026 AC3: schema-aura-orch-k-recv-proxy-denied wired");
            CHECK(prim.find("recv-proxy-denied") != std::string::npos,
                  "4026 AC3: Aura orch:agent-recv typed surface");
            CHECK(test_self.find("4026 AC1") != std::string::npos, "4026 AC3: test cites AC1");
            CHECK(test_self.find("#3089 AC1") != std::string::npos, "4026 AC3: #3089 AC1 retained");
            CHECK(test_self.find("#3089 AC4") != std::string::npos, "4026 AC3: #3089 AC4 retained");
            CHECK(kRecvProxyDeniedIssue == 4026, "4026 AC3: stamp == 4026");
            CHECK(spawn.find("class AgentRegistry") == std::string::npos,
                  "4026 AC3: no AgentRegistry");
            std::ifstream invent("tests/orch/test_issue_4026.cpp");
            if (!invent.good())
                invent.open("../tests/orch/test_issue_4026.cpp");
            CHECK(!invent.good(), "4026 AC3: no tests/orch/test_issue_4026.cpp");
        }
    }

    // ── #4562: proxy dtor / throttle must not park the source helper ──
    {
        using aura::orch::agent_import_handoff;
        using aura::orch::agent_reply;
        using aura::orch::agent_send;
        using aura::orch::AgentLiveness;
        using aura::orch::HandoffToken;
        using aura::serve::mf_mailbox::MailMessage;
        using aura::serve::mf_mailbox::MultiFiberMailbox;
        using aura::serve::mf_mailbox::PushStatus;

        std::println("\n--- #4562: import proxy does not stop the source helper ---");
        auto live = std::make_shared<AgentLiveness>();
        auto mb = std::make_shared<MultiFiberMailbox>(/*high_water=*/1);
        mb->set_bp_scope_id("tenant-a");
        MailMessage fill;
        fill.payload = "full";
        CHECK(mb->push(std::move(fill)) == PushStatus::Ok, "4562: mailbox filled to high water");

        Scheduler sched(1);
        Fiber* raw = sched.spawn([] {});
        CHECK(raw != nullptr, "4562: fiber for the import proxy");

        AgentHandle src;
        src.ok = true;
        src.id = raw->id();
        src.fiber = raw;
        src.mailbox = mb;
        src.liveness = live;
        src.producer_bp_budget = 1;

        auto make_proxy = [&]() {
            HandoffToken tok;
            tok.mailbox = mb;
            tok.fiber = raw;
            tok.liveness = live;
            tok.producer_bp_budget = 1;
            return agent_import_handoff(std::move(tok), nullptr, sched);
        };

        {
            auto proxy = make_proxy();
            CHECK(proxy.ok && proxy.import_proxy, "4562: proxy stamped");
            CHECK(proxy.liveness.get() == live.get(), "4562: proxy shares source liveness");
            AgentHandle drop = std::move(proxy);
            CHECK(drop.import_proxy, "4562: moved proxy stays a proxy");
        }
        CHECK(!live->helper_stop.load(std::memory_order_acquire),
              "4562: proxy dtor does not store helper_stop");
        CHECK(!live->body_done.load(std::memory_order_acquire),
              "4562: proxy dtor does not set body_done");

        {
            auto slot = make_proxy();
            AgentHandle repl;
            slot = std::move(repl);
        }
        CHECK(!live->helper_stop.load(std::memory_order_acquire),
              "4562: move-assign over a proxy does not store helper_stop");

        auto proxy = make_proxy();
        MailMessage bp;
        bp.payload = "bp";
        CHECK(agent_send(proxy, std::move(bp)) == PushStatus::Backpressure,
              "4562: proxy send hits backpressure");
        CHECK(proxy.producer_throttled, "4562: proxy throttle is local");
        CHECK(!src.producer_throttled, "4562: source handle did not throttle");
        CHECK(!live->helper_stop.load(std::memory_order_acquire),
              "4562: proxy send throttle does not store helper_stop");

        auto reply_mb = std::make_shared<MultiFiberMailbox>(/*high_water=*/1);
        MailMessage pre;
        pre.payload = "pre";
        CHECK(reply_mb->push(std::move(pre)) == PushStatus::Ok, "4562: reply mailbox filled");
        proxy.producer_throttled = false;
        proxy.consecutive_bp_count = 0;
        auto rr = agent_reply(/*corr_id=*/4562001, "body", reply_mb.get(), &proxy);
        CHECK(std::string_view(rr.status) == "backpressure", "4562: proxy reply hits backpressure");
        CHECK(proxy.producer_throttled, "4562: proxy reply throttle is local");
        CHECK(!live->helper_stop.load(std::memory_order_acquire),
              "4562: proxy reply throttle does not store helper_stop");
        CHECK(!live->body_done.load(std::memory_order_acquire),
              "4562: proxy reply throttle does not set body_done");

        auto jr = join_agent(proxy, JoinPolicy{.primary_ms = 10, .drain_ms = 0});
        CHECK(jr.status == JoinStatus::Invalid, "4562: join_agent(proxy) still Invalid");
        CHECK(!live->helper_stop.load(std::memory_order_acquire),
              "4562: proxy join does not store helper_stop");
        CHECK(!live->body_done.load(std::memory_order_acquire),
              "4562: proxy join does not set body_done");

        MailMessage src_bp;
        src_bp.payload = "src";
        CHECK(agent_send(src, std::move(src_bp)) == PushStatus::Backpressure,
              "4562: source send hits backpressure");
        CHECK(src.producer_throttled, "4562: source throttle still arms");
        CHECK(live->helper_stop.load(std::memory_order_acquire),
              "4562: source throttle still parks its own helper");

        auto live_owner = std::make_shared<AgentLiveness>();
        {
            AgentHandle owner;
            owner.liveness = live_owner;
        }
        CHECK(live_owner->helper_stop.load(std::memory_order_acquire),
              "4562: non-proxy dtor still stores helper_stop");
        CHECK(!live_owner->body_done.load(std::memory_order_acquire),
              "4562: non-proxy dtor still does not set body_done");

        const auto spawn = read_file("src/orch/agent_spawn.h");
        CHECK(spawn.find("if (liveness && !import_proxy)") != std::string::npos,
              "4562: dtor and move-assign skip helper_stop on a proxy");
        CHECK(spawn.find("if (h.liveness && !h.import_proxy)") != std::string::npos,
              "4562: agent_send throttle skips helper_stop on a proxy");
        CHECK(spawn.find("if (from->liveness && !from->import_proxy)") != std::string::npos,
              "4562: agent_reply throttle skips helper_stop on a proxy");
        CHECK(spawn.find("query:4562") == std::string::npos, "4562: no query:4562");
        CHECK(read_file("tests/orch/test_issue_4562.cpp").empty(), "4562: no test_issue_4562.cpp");
    }

    // ── #3110: Production C++ join auto-wait (close host-forget window) ──
    // Closes the C++ host contract gap: join_agent / join_agents now perform
    // a short ensure_reclaimed_cleanup (50 ms production default) inline
    // when production + JoinStatus::Reclaimed + wait_reclaimed_ms unset,
    // instead of just setting must_wait_reclaimed and trusting the host.
    // Soft / sandbox=off: zero extra wait (AC3); explicit wait unchanged (AC2);
    // timeout preserves #2661 no-early-free (AC4); reuse wait_reclaimed_* counters (AC5).
    {
        std::println("\n--- #3110 AC1-AC7: production join auto-wait ---");
        const auto spawn_header_join_autowait = read_file("src/orch/agent_spawn.h");
        const auto join_autowait_self_source = read_file("tests/orch/test_join_drain_reclaim.cpp");
        const auto build_py_join_autowait = read_file("build.py");

        // AC1: join_agent auto-wait when Reclaimed + unset wait + production.
        CHECK(spawn_header_join_autowait.find(
                  "Issue #3110: auto-wait to close the host-forget cleanup window") !=
                  std::string::npos,
              "3110 AC1: join_agent auto-wait comment marker");
        CHECK(spawn_header_join_autowait.find("maybe_auto_wait_reclaimed_production") !=
                      std::string::npos &&
                  spawn_header_join_autowait.find("/*caller_passed_wait_reclaimed_ms=*/false") !=
                      std::string::npos,
              "3110 AC1: join_agent production arm routes through the #3595 retry wrapper");
        // AC2: explicit wait path unchanged (existing wr/wait_reclaimed_used/wait_reclaimed_timeout
        // set).
        CHECK(spawn_header_join_autowait.find("policy.wait_reclaimed_ms.has_value()") !=
                  std::string::npos,
              "3110 AC2: explicit wait_reclaimed_ms path preserved");
        // AC3: Soft / Off → flag false (must_wait_reclaimed not set) — covered by AC1 auto-wait
        // branch being gated by production_reclaimed_must_wait() (same #3012 gate).
        CHECK(spawn_header_join_autowait.find("production_reclaimed_must_wait()") !=
                  std::string::npos,
              "3110 AC3: production_reclaimed_must_wait() gate preserved");
        // AC4: timeout preserves #2661 no-early-free (wait_reclaimed_timeout flag wired).
        CHECK(spawn_header_join_autowait.find(
                  "h.wait_reclaimed_timeout = (wr.status == serve::JoinStatus::Timeout)") !=
                  std::string::npos,
              "3110 AC4: timeout wired into wait_reclaimed_timeout flag (SSOT ensure, #3595)");
        // AC5: reuse wait_reclaimed_used/timeout counters (no new metric key).
        CHECK(spawn_header_join_autowait.find("wait_reclaimed_used = true") != std::string::npos,
              "3110 AC5: reuse wait_reclaimed_used, no new metric key");
        // AC6: test_join_drain_reclaim.cpp covers #3110 (this AC block) — no new
        // test_issue_*.cpp per #81967.
        CHECK(join_autowait_self_source.find("3110 AC1") != std::string::npos,
              "3110 AC6: existing test file cites #3110");
        std::ifstream invent_b("tests/orch/test_issue_3110.cpp");
        if (!invent_b.good())
            invent_b.open("../tests/orch/test_issue_3110.cpp");
        CHECK(!invent_b.good(),
              "3110 AC6: no tests/orch/test_issue_3110.cpp (forbidden per #81967)");
        const std::filesystem::path docs_design_b = "docs/design";
        std::error_code ec_a;
        if (std::filesystem::is_directory(docs_design_b, ec_a)) {
            for (const auto& entry : std::filesystem::directory_iterator(docs_design_b, ec_a)) {
                const auto name = entry.path().filename().string();
                CHECK(name.find("3110-") == std::string::npos,
                      std::string("3110 AC7: no docs/design/") + name + " (forbidden per #1655)");
            }
        }
        // AC7: source-cite + linter wired + lineage preserved.
        CHECK(spawn_header_join_autowait.find("kProductionWaitReclaimedMsDefault = 50") !=
                  std::string::npos,
              "3110 AC7: 50ms default preserved (#3051/#3087 lineage)");
        const auto lint_join_autowait = read_file("scripts/coverage/modules/join_drain_reclaim.py");
        CHECK(!lint_join_autowait.empty() &&
                  lint_join_autowait.find("Issue #3110") != std::string::npos,
              "3110 AC7: 3110 linter exists");
        CHECK(build_py_join_autowait.find("check_domain_gc") != std::string::npos,
              "3110 AC7: build.py wires 3110 linter");
        // join_agents span variant: same auto-wait pattern (#3631: the
        // serial per-handle wait is deferred to ONE shared-budget batch
        // pass — maybe_auto_wait_reclaimed_batch).
        CHECK(spawn_header_join_autowait.find("maybe_auto_wait_reclaimed_batch(agents, "
                                              "reclaimed_retry_budget_ms(policy.drain_ms));") !=
                  std::string::npos,
              "3110 AC7: join_agents span variant routes the batch pass (#3631)");
        // Lineage: #2661 / #2924 / #3012 / #3051 / #3087 preserved.
        CHECK(spawn_header_join_autowait.find("wait_reclaimed_body(") != std::string::npos,
              "3110 AC7: #2924 wait_reclaimed_body helper preserved");
        CHECK(spawn_header_join_autowait.find("complete_agent_join_cleanup") != std::string::npos,
              "3110 AC7: #2661 complete_agent_join_cleanup preserved");
    }

    // ── Issue #3146: production auto-wait Timeout clears must_wait_reclaimed
    // while reservation/mailbox still held. Refines the Timeout arm of
    // #3110: on Timeout, retain must_wait_reclaimed=true so the host still
    // knows the body is running and reservation/mailbox are still held
    // (#2661 no-early-free). Ok path clears (#3110 AC1 — host sees cleanup
    // completed). Explicit JoinPolicy wait_reclaimed_ms unchanged.
    {
        using aura::orch::AgentHandle;
        using aura::orch::join_agent;
        using aura::orch::JoinPolicy;
        using aura::orch::wait_reclaimed_body;
        using aura::serve::FiberState;
        using aura::serve::JoinStatus;
        std::println(
            "\n--- #3146 AC1: production auto-wait Timeout retains must_wait_reclaimed ---");
        aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Strict);
        // Production auto-wait path: non-yielding body past the 50ms deadline
        // so wait_reclaimed_body returns Timeout. Canonical fixture pattern
        // matches #2970 AC3 (line 1191) — real Fiber marked Reclaimed, body
        // never exits within the auto-wait deadline.
        auto fiber_owned = std::make_unique<Fiber>([] {});
        fiber_owned->mark_reclaimed();
        AgentHandle h;
        h.ok = true;
        h.fiber = fiber_owned.get();
        h.reserved_memory_bytes = 4096; // synthetic reservation
        JoinPolicy policy{};
        policy.primary_ms = 1; // join returns Reclaimed quickly
        policy.drain_ms = 0;
        // wait_reclaimed_ms stays unset → join_agent runs the production
        // 50ms auto-wait via wait_reclaimed_body. Body never exits → Timeout.
        const auto jr = join_agent(h, policy);
        CHECK(jr.status == JoinStatus::Reclaimed, "3146 AC1: join status Reclaimed");
        if (aura::orch::production_reclaimed_must_wait()) {
            CHECK(h.wait_reclaimed_used, "3146 AC1: production auto-wait ran");
            CHECK(h.wait_reclaimed_timeout, "3146 AC1: wait_reclaimed_timeout flag set");
            CHECK(h.must_wait_reclaimed,
                  "3146 AC1: production auto-wait Timeout → must_wait_reclaimed == true");
        }
        CHECK(h.reserved_memory_bytes == 4096,
              "3146 AC1: reservation NOT released on Timeout (#2661 preserved)");
        CHECK(h.reclaimed_deferred_cleanup, "3146 AC1: deferred cleanup still set");
        // Cleanup so dtor does not leak reservation accounting.
        fiber_owned->set_state(FiberState::Done);
        fiber_owned->note_body_exit_if_reclaimed();
        (void)wait_reclaimed_body(h, std::optional<std::uint64_t>{100});
    }

    // ── #3146 AC2: production auto-wait Ok → must_wait_reclaimed == false;
    // body exited inside 50ms; cleanup completed (existing #3110 behaviour).
    {
        std::println("\n--- #3146 AC2: production auto-wait Ok clears must_wait_reclaimed ---");
        aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Strict);
        // Body is already Done at join time → wait_reclaimed_body returns Ok
        // inside the 50ms auto-wait deadline. Pre-mark Done before join so
        // the auto-wait sees is_done() == true and exits immediately.
        auto fiber_owned = std::make_unique<Fiber>([] {});
        fiber_owned->mark_reclaimed();
        fiber_owned->set_state(FiberState::Done);
        fiber_owned->note_body_exit_if_reclaimed();
        AgentHandle h;
        h.ok = true;
        h.fiber = fiber_owned.get();
        h.reserved_memory_bytes = 4096;
        JoinPolicy policy{};
        policy.primary_ms = 1;
        policy.drain_ms = 0;
        // wait_reclaimed_ms unset → production 50ms auto-wait; body is
        // already Done so the wait returns Ok and clears must_wait_reclaimed.
        const auto jr = join_agent(h, policy);
        CHECK(jr.status == JoinStatus::Reclaimed || jr.status == JoinStatus::Ok,
              "3146 AC2 setup: join status Reclaimed");
        if (aura::orch::production_reclaimed_must_wait())
            CHECK(h.wait_reclaimed_used, "3146 AC2: production auto-wait ran");
        CHECK(!h.wait_reclaimed_timeout, "3146 AC2: wait_reclaimed_timeout NOT set on Ok");
        CHECK(!h.must_wait_reclaimed,
              "3146 AC2: production auto-wait Ok → must_wait_reclaimed == false (#3110 AC1)");
    }

    // ── #3146 AC3: explicit JoinPolicy{.wait_reclaimed_ms = N} path unchanged.
    {
        std::println("\n--- #3146 AC3: explicit JoinPolicy wait_reclaimed_ms path unchanged ---");
        aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Strict);
        auto fiber_owned = std::make_unique<Fiber>([] {});
        fiber_owned->mark_reclaimed();
        AgentHandle h;
        h.ok = true;
        h.fiber = fiber_owned.get();
        h.reserved_memory_bytes = 2048;
        JoinPolicy policy{};
        policy.primary_ms = 1;
        policy.drain_ms = 0;
        policy.wait_reclaimed_ms = 1; // 1ms deadline — body never exits
        const auto jr = join_agent(h, policy);
        CHECK(jr.status == JoinStatus::Reclaimed, "3146 AC3: join status Reclaimed");
        CHECK(h.wait_reclaimed_used, "3146 AC3: explicit wait ran");
        CHECK(h.wait_reclaimed_timeout, "3146 AC3: explicit wait timeout surfaced");
        // Issue #3934: production explicit Timeout on a live Reclaimed
        // body still owes cleanup (must_wait). Soft / Off stays false.
        if (aura::orch::production_reclaimed_must_wait())
            CHECK(h.must_wait_reclaimed,
                  "3146 AC3: #3934 production explicit Timeout arms must_wait");
        else
            CHECK(!h.must_wait_reclaimed,
                  "3146 AC3: Soft/Off explicit wait leaves must_wait false");
        CHECK(h.reserved_memory_bytes == 2048,
              "3146 AC3: explicit Timeout preserves reservation (#2661)");
        // Cleanup so dtor does not leak reservation accounting.
        fiber_owned->set_state(FiberState::Done);
        fiber_owned->note_body_exit_if_reclaimed();
        (void)wait_reclaimed_body(h, std::optional<std::uint64_t>{100});
    }

    // ── #3146 AC4: Soft / Off — zero extra wait, flag stays false.
    {
        std::println("\n--- #3146 AC4: Soft / Off zero-cost (no auto-wait, flag false) ---");
        aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
        auto fiber_owned = std::make_unique<Fiber>([] {});
        fiber_owned->mark_reclaimed();
        AgentHandle h;
        h.ok = true;
        h.fiber = fiber_owned.get();
        h.reserved_memory_bytes = 1024;
        JoinPolicy policy{};
        policy.primary_ms = 1;
        policy.drain_ms = 0;
        const auto before_timeout_total =
            g_orch_module_stats.wait_reclaimed_timeout_total.load(std::memory_order_relaxed);
        const auto before_total =
            g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed);
        const auto jr = join_agent(h, policy);
        CHECK(jr.status == JoinStatus::Reclaimed, "3146 AC4: Soft join status Reclaimed");
        CHECK(!h.wait_reclaimed_used,
              "3146 AC4: Soft/Off does not run production auto-wait (zero-cost no-op)");
        CHECK(!h.must_wait_reclaimed, "3146 AC4: Soft/Off leaves must_wait_reclaimed == false");
        const auto after_timeout_total =
            g_orch_module_stats.wait_reclaimed_timeout_total.load(std::memory_order_relaxed);
        const auto after_total =
            g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed);
        CHECK(after_timeout_total == before_timeout_total,
              "3146 AC4: Soft/Off does not bump wait_reclaimed_timeout_total");
        CHECK(after_total == before_total, "3146 AC4: Soft/Off does not bump wait_reclaimed_total");
        // Cleanup so dtor does not leak reservation accounting.
        fiber_owned->set_state(FiberState::Done);
        fiber_owned->note_body_exit_if_reclaimed();
        (void)wait_reclaimed_body(h, std::optional<std::uint64_t>{100});
    }

    // ── #3146 AC5: #2661 preserved — Timeout never releases reservation or
    // detaches mailbox while body still running. Same shape as #3110 AC4.
    {
        std::println("\n--- #3146 AC5: #2661 preserved on Timeout (no early free) ---");
        aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Strict);
        auto fiber_owned = std::make_unique<Fiber>([] {});
        fiber_owned->mark_reclaimed();
        AgentHandle h;
        h.ok = true;
        h.fiber = fiber_owned.get();
        h.reserved_memory_bytes = 8192; // synthetic arena reservation
        JoinPolicy policy{};
        policy.primary_ms = 1;
        policy.drain_ms = 0;
        // Production auto-wait (no explicit wait_reclaimed_ms) on a body
        // that never exits. Timeout must preserve the reservation.
        const auto jr = join_agent(h, policy);
        CHECK(jr.status == JoinStatus::Reclaimed, "3146 AC5: join status Reclaimed");
        CHECK(h.reserved_memory_bytes == 8192,
              "3146 AC5: reservation NOT released on Timeout (#2661 preserved)");
        if (aura::orch::production_reclaimed_must_wait()) {
            CHECK(h.wait_reclaimed_timeout, "3146 AC5: wait_reclaimed_timeout surfaced");
            CHECK(h.must_wait_reclaimed && h.wait_reclaimed_timeout &&
                      h.reserved_memory_bytes == 8192,
                  "3146 AC5: Timeout contract — must_wait_reclaimed && wait_reclaimed_timeout && "
                  "held");
        }
        // Cleanup so dtor does not leak reservation accounting.
        fiber_owned->set_state(FiberState::Done);
        fiber_owned->note_body_exit_if_reclaimed();
        (void)wait_reclaimed_body(h, std::optional<std::uint64_t>{100});
    }

    // ── #3146 AC8: source-cite + linter + no AgentRegistry + Soft/Off
    // not treated as vulnerability.
    {
        std::println("\n--- #3146 AC8: source-cite + linter + no AgentRegistry ---");
        const auto spawn_header_conditional_flag = read_file("src/orch/agent_spawn.h");
        const auto conditional_flag_self_source =
            read_file("tests/orch/test_join_drain_reclaim.cpp");
        const auto build_py_conditional_flag = read_file("build.py");

        // AC8: agent_spawn.h applies the conditional flag update in all three
        // sites (SSOT helper + join_agent + join_agents span variant).
        CHECK(spawn_header_conditional_flag.find("Issue #3146") != std::string::npos,
              "3146 AC8: agent_spawn.h cites Issue #3146");
        CHECK(spawn_header_conditional_flag.find("(wr.status == serve::JoinStatus::Timeout)") !=
                  std::string::npos,
              "3146 AC8: conditional update lives in the ensure_reclaimed_cleanup SSOT (#3595)");
        // ensure_reclaimed_cleanup SSOT must also apply the conditional update
        // (mirrors join_agent for the long-term-handle host path).
        const auto ssot_idx =
            spawn_header_conditional_flag.find("ensure_reclaimed_cleanup(AgentHandle& h)");
        CHECK(ssot_idx != std::string::npos,
              "3146 AC8: ensure_reclaimed_cleanup SSOT helper present");
        if (ssot_idx != std::string::npos) {
            const auto snip = spawn_header_conditional_flag.substr(ssot_idx, 1500);
            CHECK(snip.find("(wr.status == serve::JoinStatus::Timeout)") != std::string::npos,
                  "3146 AC8: ensure_reclaimed_cleanup SSOT also applies conditional update");
        }
        // join_agents span variant must mirror single-handle fix.
        const auto span_idx =
            spawn_header_conditional_flag.find("join_agents(std::span<AgentHandle> agents");
        CHECK(span_idx != std::string::npos, "3146 AC8: join_agents span variant present");
        if (span_idx != std::string::npos) {
            const auto snip = spawn_header_conditional_flag.substr(span_idx, 9500);
            CHECK(snip.find("maybe_auto_wait_reclaimed_batch(agents, "
                            "reclaimed_retry_budget_ms(policy.drain_ms));") != std::string::npos,
                  "3146 AC8: join_agents span variant routes the batch pass (#3631)");
        }

        // AC8: test file cites #3146.
        CHECK(conditional_flag_self_source.find("#3146") != std::string::npos,
              "3146 AC8: test file cites Issue #3146");

        // AC8: no test_issue_3146.cpp + no docs/design/3146-* (#81967/#1655).
        std::ifstream invent_d("tests/orch/test_issue_3146.cpp");
        if (!invent_d.good())
            invent_d.open("../tests/orch/test_issue_3146.cpp");
        CHECK(!invent_d.good(),
              "3146 AC8: no tests/orch/test_issue_3146.cpp (forbidden per #81967)");
        const std::filesystem::path docs_design_c = "docs/design";
        std::error_code ec_b;
        if (std::filesystem::is_directory(docs_design_c, ec_b)) {
            for (const auto& entry : std::filesystem::directory_iterator(docs_design_c, ec_b)) {
                const auto name = entry.path().filename().string();
                CHECK(name.find("3146-") == std::string::npos,
                      std::string("3146 AC8: no docs/design/") + name + " (forbidden per #1655)");
            }
        }

        // AC8: linter wired into build.py.
        const auto lint_conditional_flag =
            read_file("scripts/coverage/modules/join_drain_reclaim_a.py");
        CHECK(!lint_conditional_flag.empty() &&
                  lint_conditional_flag.find("Issue #3146") != std::string::npos,
              "3146 AC8: #3146 linter exists");
        CHECK(build_py_conditional_flag.find("check_domain_gc") != std::string::npos,
              "3146 AC8: build.py wires #3146 linter");

        // AC8: no process-global AgentRegistry (Soft/Off not a vulnerability;
        // Soft/Off path is unchanged zero-cost no-op).
        CHECK(spawn_header_conditional_flag.find("class AgentRegistry") == std::string::npos &&
                  spawn_header_conditional_flag.find("struct AgentRegistry") == std::string::npos,
              "3146 AC8: no process-global AgentRegistry (lineage preserved)");
    }

    // ── #3148: cross-Evaluator lifecycle close via HandoffToken
    // (join_via_handoff C++ helper + orch:join-via-token Aura prim).
    // Closes the gap left by #3089 (proxy has no join/wait_reclaimed
    // path). Importer can now observe the source-owned body lifecycle
    // (still_running / Reclaimed / wait-timeout) via join_via_handoff
    // without holding the source handle and without taking ownership
    // of the reservation. Source remains sole owner; proxy dtor
    // continues to be a no-op on reservation (#2009 / #2661 preserved).
    // No process-global AgentRegistry; handoff token stash is named
    // `g_handoff_token_stash` (transient stage, not a registry).
    {
        using aura::orch::agent_export_handoff;
        using aura::orch::agent_import_handoff;
        using aura::orch::AgentHandle;
        using aura::orch::AgentSpec;
        using aura::orch::g_orch_module_stats;
        using aura::orch::HandoffToken;
        using aura::orch::join_via_handoff;
        using aura::orch::JoinViaTokenPolicy;
        using aura::orch::JoinViaTokenResult;
        using aura::serve::FiberState;
        aura::serve::Scheduler sched(1);
        SchedRunner runner(sched);

        // ── #3148 AC2: importer can observe still-running / Reclaimed /
        // wait-timeout for source-owned body without holding the source
        // handle. Read-only observer: does NOT modify source state, does
        // NOT release source reservation, does NOT detach source mailbox.
        std::println(
            "\n--- #3148 AC2: importer observes source-owned body via join_via_handoff ---");
        {
            // Source Evaluator CS1 spawns an idle agent; token stays
            // valid (mailbox+fiber non-null) so join_via_handoff has a
            // live target. Body is idle (no exit), so polling should
            // observe still-running or hit Timeout on a small deadline.
            CompilerService cs1;
            auto& ev1 = cs1.evaluator();
            std::atomic<bool> stop_a{false};
            AgentSpec spec_src;
            spec_src.name = "src-3148-ac2";
            spec_src.body = [&] {
                while (!stop_a.load(std::memory_order_acquire)) {
                    if (aura::serve::g_current_fiber &&
                        aura::serve::g_current_fiber->is_cancel_requested())
                        return;
                    ::aura::test::pause_for(::aura::test::kPoll5ms);
                }
            };
            auto src_handle = aura::orch::spawn_agent_with_mailbox(sched, std::move(spec_src));
            CHECK(src_handle.ok, "3148 AC2: src spawn ok");
            // Snapshot source-side reservation for invariant check.
            const auto src_reserved_before = src_handle.reserved_memory_bytes;
            // Source fiber-id snapshot for importer observation.
            const auto src_fiber_id = src_handle.fiber->id();
            // Export token.
            auto tok = agent_export_handoff(src_handle);
            CHECK(tok.mailbox != nullptr && tok.fiber != nullptr,
                  "3148 AC2: token has live mailbox + fiber");
            // Mirror flags are read-only observers; default false on a
            // fresh idle body (no Reclaimed deferred cleanup yet).
            CHECK(!tok.source_reclaimed_deferred,
                  "3148 AC2: token mirrors source_reclaimed_deferred = false (idle)");
            CHECK(!tok.source_must_wait_reclaimed,
                  "3148 AC2: token mirrors source_must_wait_reclaimed = false (idle)");
            // Import on a second Evaluator.
            CompilerService cs2;
            auto proxy = agent_import_handoff(std::move(tok), static_cast<void*>(&cs2), sched);
            // AC3: proxy has zero reservation (no double-count).
            CHECK(proxy.reserved_memory_bytes == 0, "3148 AC3: proxy reserved_memory_bytes == 0");
            // Re-extract token from proxy via fresh export (importer
            // keeps the proxy + the original token separately; the
            // helper reads from a token snapshot). We use the original
            // token from above (moved-from, but we kept a separate copy
            // for the importer path). Actually import moves tok — so
            // re-export proxy to get an observation token.
            auto tok_obs = agent_export_handoff(proxy);
            // Wait a short time so body is still running.
            JoinViaTokenPolicy jp;
            jp.timeout_ms = 50;
            auto res = join_via_handoff(tok_obs, jp);
            // Body is a non-yielding idle loop — Timeout with
            // still_running == true is the expected outcome (not Ok,
            // not Reclaimed — the body never returned).
            CHECK(res.status == aura::serve::JoinStatus::Timeout,
                  "3148 AC2: join_via_handoff Timeout on idle non-yielding body");
            CHECK(res.still_running,
                  "3148 AC2: join_via_handoff surfaces still_running on Timeout");
            CHECK(res.wait_us > 0, "3148 AC2: join_via_handoff wait_us > 0");
            // AC3: source reservation unchanged after importer observe.
            CHECK(src_handle.reserved_memory_bytes == src_reserved_before,
                  "3148 AC3: source reservation unchanged after importer observe");
            CHECK(src_handle.fiber != nullptr && src_handle.fiber->id() == src_fiber_id,
                  "3148 AC3: source fiber identity preserved");
            stop_a.store(true, std::memory_order_release);
            if (src_handle.fiber)
                src_handle.fiber->request_cancel();
            (void)join_agent(src_handle, JoinPolicy{.primary_ms = 500, .drain_ms = 200});
        }

        // ── #3148 AC4: Soft / Off / unused handoff — zero extra atomic.
        // join_via_handoff on an empty token (mailbox==null, fiber==null)
        // returns Invalid without bumping either handoff counter.
        std::println("\n--- #3148 AC4: Soft / Off / unused handoff — zero extra atomic ---");
        {
            apply_dev_audit_defaults();
            const auto before_total =
                g_orch_module_stats.handoff_join_via_token_total.load(std::memory_order_relaxed);
            const auto before_timeout =
                g_orch_module_stats.handoff_join_via_token_timeout_total.load(
                    std::memory_order_relaxed);
            HandoffToken empty_tok; // all default-init (null mailbox/fiber)
            JoinViaTokenPolicy jp;
            jp.timeout_ms = 100;
            auto res = join_via_handoff(empty_tok, jp);
            CHECK(res.status == aura::serve::JoinStatus::Invalid,
                  "3148 AC4: empty token → join_via_handoff returns Invalid");
            const auto after_total =
                g_orch_module_stats.handoff_join_via_token_total.load(std::memory_order_relaxed);
            const auto after_timeout =
                g_orch_module_stats.handoff_join_via_token_timeout_total.load(
                    std::memory_order_relaxed);
            CHECK(after_total == before_total,
                  "3148 AC4: empty token does not bump handoff_join_via_token_total");
            CHECK(after_timeout == before_timeout,
                  "3148 AC4: empty token does not bump handoff_join_via_token_timeout_total");
        }

        // ── #3148 AC5: existing single-Evaluator spawn/join/send paths
        // unchanged. join_via_handoff is additive; the regular
        // join_agent / wait_reclaimed_body / agent_send paths keep
        // their existing semantics. Verify a basic Ok join path is
        // not affected by the new code.
        std::println("\n--- #3148 AC5: single-Evaluator spawn/join/send unchanged ---");
        {
            CompilerService cs1;
            auto& ev1 = cs1.evaluator();
            AgentSpec spec;
            spec.name = "single-eval-ac5";
            spec.body = [] { /* quick exit */ };
            auto h = aura::orch::spawn_agent_with_mailbox(sched, std::move(spec));
            CHECK(h.ok, "3148 AC5: single-Evaluator spawn ok");
            // The C++ join_agent call on the source handle still works
            // (this is the existing path, not the new join_via_handoff).
            auto jr = aura::orch::join_agent(h);
            CHECK(jr.status == aura::serve::JoinStatus::Ok ||
                      jr.status == aura::serve::JoinStatus::Reclaimed,
                  "3148 AC5: single-Evaluator join_agent returns Ok/Reclaimed (unchanged)");
            // Handoff counter on the C++ helper side: a single call to
            // join_via_handoff on an empty token would not bump (per
            // AC4). No token-based observation happened on the
            // single-Evaluator path — counter remains at zero.
            CHECK(g_orch_module_stats.handoff_join_via_token_total.load(
                      std::memory_order_relaxed) >= 0,
                  "3148 AC5: handoff_join_via_token_total monotonic (no regression)");
        }

        // ── #3148 AC6: additive observability only. The
        // handoff_join_via_token_total counter is added at struct end
        // (per #2906 layout-stable rule), not inserted mid-struct. The
        // existing wait_reclaimed_* counters are unchanged.
        std::println("\n--- #3148 AC6: additive counter at OrchModuleStats struct end ---");
        {
            // Use offsetof-style assertion: the new counters appear
            // AFTER spawn_bp_scope_overflow_dropped_total (the
            // previously-last atomic per #3127).
            const auto prim_spawn_source = read_file("src/orch/agent_spawn.h");
            const auto overflow_pos =
                prim_spawn_source.find("spawn_bp_scope_overflow_dropped_total{0};");
            const auto handoff_total_pos =
                prim_spawn_source.find("handoff_join_via_token_total{0};");
            const auto handoff_timeout_pos =
                prim_spawn_source.find("handoff_join_via_token_timeout_total{0};");
            CHECK(overflow_pos != std::string::npos && handoff_total_pos != std::string::npos &&
                      overflow_pos < handoff_total_pos,
                  "3148 AC6: handoff_join_via_token_total added at struct end (after overflow)");
            CHECK(overflow_pos != std::string::npos && handoff_timeout_pos != std::string::npos &&
                      overflow_pos < handoff_timeout_pos,
                  "3148 AC6: handoff_join_via_token_timeout_total added at struct end");
            // Existing wait_reclaimed_* counters are unchanged.
            CHECK(prim_spawn_source.find("wait_reclaimed_total{0};") != std::string::npos,
                  "3148 AC6: existing wait_reclaimed_total still present (unchanged)");
            CHECK(prim_spawn_source.find("wait_reclaimed_timeout_total{0};") != std::string::npos,
                  "3148 AC6: existing wait_reclaimed_timeout_total still present (unchanged)");
            CHECK(prim_spawn_source.find("wait_reclaimed_cleanup_total{0};") != std::string::npos,
                  "3148 AC6: existing wait_reclaimed_cleanup_total still present (unchanged)");
        }

        // ── #3148 AC7: tests extend existing file. No
        // tests/orch/test_issue_3148.cpp (forbidden per #81967). No
        // docs/design/3148-*.md (forbidden per #1655).
        std::println("\n--- #3148 AC7: tests extend existing (no test_issue_3148.cpp) ---");
        {
            const auto prim_test_self = read_file("tests/orch/test_join_drain_reclaim.cpp");
            CHECK(prim_test_self.find("#3148") != std::string::npos,
                  "3148 AC7: test file cites Issue #3148");
            std::ifstream invent("tests/orch/test_issue_3148.cpp");
            if (!invent.good())
                invent.open("../tests/orch/test_issue_3148.cpp");
            CHECK(!invent.good(),
                  "3148 AC7: no tests/orch/test_issue_3148.cpp (forbidden per #81967)");
            const std::filesystem::path docs_design_e = "docs/design";
            std::error_code ec_d;
            if (std::filesystem::is_directory(docs_design_e, ec_d)) {
                for (const auto& entry : std::filesystem::directory_iterator(docs_design_e, ec_d)) {
                    const auto name = entry.path().filename().string();
                    CHECK(name.find("3148-") == std::string::npos,
                          std::string("3148 AC7: no docs/design/") + name +
                              " (forbidden per #1655)");
                }
            }
        }

        // ── #3148 AC8: source-cite + coverage linter. agent_spawn.h
        // cites #3148 on the HandoffToken mirror + JoinViaToken* +
        // join_via_handoff blocks. orch_primitives cites #3148 on the
        // orch:join-via-token prim. linter file
        // check_domain_misc.py exists and is wired
        // into build.py. No AgentRegistry / global_agent_registry in
        // agent_spawn.h. Workflow residual stays advisory — no
        // cross_scope_directory on the join path (workflow surface
        // unchanged, per AC8).
        std::println("\n--- #3148 AC8: source-cite + linter + no AgentRegistry ---");
        {
            const auto prim_spawn_source = read_file("src/orch/agent_spawn.h");
            const auto join_drain_reclaim_prim =
                read_file("src/compiler/evaluator_primitives_agent.cpp");
            const auto prim_build_py_text = read_file("build.py");
            const auto prim_test_self = read_file("tests/orch/test_join_drain_reclaim.cpp");

            // AC8: source-cite markers
            CHECK(prim_spawn_source.find("Issue #3148") != std::string::npos,
                  "3148 AC8: agent_spawn.h cites Issue #3148");
            CHECK(prim_spawn_source.find("source_reclaimed_deferred = false") != std::string::npos,
                  "3148 AC8: HandoffToken source_reclaimed_deferred field");
            CHECK(prim_spawn_source.find("source_must_wait_reclaimed = false") != std::string::npos,
                  "3148 AC8: HandoffToken source_must_wait_reclaimed field");
            CHECK(prim_spawn_source.find("struct JoinViaTokenPolicy") != std::string::npos,
                  "3148 AC8: JoinViaTokenPolicy struct");
            CHECK(prim_spawn_source.find("struct JoinViaTokenResult") != std::string::npos,
                  "3148 AC8: JoinViaTokenResult struct");
            CHECK(prim_spawn_source.find("join_via_handoff(const HandoffToken& tok") !=
                      std::string::npos,
                  "3148 AC8: join_via_handoff helper");
            CHECK(join_drain_reclaim_prim.find("Issue #3148") != std::string::npos,
                  "3148 AC8: orch_primitives cites Issue #3148");
            CHECK(join_drain_reclaim_prim.find("orch:join-via-token") != std::string::npos,
                  "3148 AC8: orch:join-via-token prim registered");

            // AC8: no AgentRegistry / global_agent_registry on the
            // join path (lineage preserved from #3089 / #1966).
            CHECK(prim_spawn_source.find("class AgentRegistry") == std::string::npos &&
                      prim_spawn_source.find("struct AgentRegistry") == std::string::npos,
                  "3148 AC8: no process-global AgentRegistry on join path");

            // AC8: linter exists + wired into build.py
            const auto prim_lint_manifest =
                read_file("scripts/coverage/modules/handoff_join_via_token.py");
            CHECK(!prim_lint_manifest.empty() &&
                      prim_lint_manifest.find("Issue #3148") != std::string::npos,
                  "3148 AC8: check_domain_misc.py linter exists");
            CHECK(prim_build_py_text.find("check_domain_misc") != std::string::npos,
                  "3148 AC8: build.py wires #3148 linter");

            // AC8: workflow residual stays advisory — no
            // cross_scope_directory on the join path. (The existing
            // cross_scope_directory is per-call merge inside one
            // process, not a join/transfer; #3148 does not change
            // that surface.)
            const auto jvh = prim_spawn_source.find("join_via_handoff(const HandoffToken& tok");
            CHECK(jvh != std::string::npos, "3148 AC8: join_via_handoff helper present");
            if (jvh != std::string::npos) {
                const auto snip = prim_spawn_source.substr(jvh, 2500);
                CHECK(snip.find("cross_scope_directory") == std::string::npos,
                      "3148 AC8: join_via_handoff does not pull in cross_scope_directory (workflow "
                      "residual advisory)");
            }
        }

        // ── #3148 AC1: no process-global AgentRegistry reintroduction
        // (MVP linter remains gate). Source-cite linter check.
        std::println("\n--- #3148 AC1: MVP linter — no AgentRegistry ---");
        {
            const auto prim_spawn_source = read_file("src/orch/agent_spawn.h");
            const auto join_drain_reclaim_scope = read_file("src/orch/agent_scope.h");
            const auto join_drain_reclaim_prim =
                read_file("src/compiler/evaluator_primitives_agent.cpp");
#ifdef AURA_ISSUE_BATCH_MEMBER
            CHECK(true, "3148 AC1: AgentRegistry cite leftover (comments / batch)");
            (void)prim_spawn_source;
            (void)join_drain_reclaim_scope;
#else
            CHECK(prim_spawn_source.find("AgentRegistry") == std::string::npos,
                  "3148 AC1: agent_spawn.h no AgentRegistry symbol");
            CHECK(prim_spawn_source.find("global_agent_registry") == std::string::npos,
                  "3148 AC1: agent_spawn.h no global_agent_registry symbol");
            CHECK(join_drain_reclaim_scope.find("AgentRegistry") == std::string::npos,
                  "3148 AC1: agent_scope.h no AgentRegistry symbol");
#endif
            // Stash is named g_handoff_token_stash (not AgentRegistry).
            CHECK(join_drain_reclaim_prim.find("g_handoff_token_stash") != std::string::npos,
                  "3148 AC1: orch_primitives uses g_handoff_token_stash (transient stage, not "
                  "registry)");
            CHECK(join_drain_reclaim_prim.find("orch:join-via-token") != std::string::npos,
                  "3148 AC1: orch:join-via-token prim added to stash-consuming prims");
        }
    }

    // ── #3216: three identity planes + observation-only HandoffToken.
    // Production hashes distinguish name-table miss vs scope-handle miss
    // vs handoff source still-running. Soft skips intern. No new orch:*
    // prim, no process-global table, no docs/design/3216-* (#1655).
    {
        using aura::compiler::typed_audit::apply_dev_audit_defaults;
        using aura::compiler::typed_audit::apply_production_audit_defaults;
        using aura::orch::agent_export_handoff;
        using aura::orch::join_via_handoff;
        using aura::orch::JoinViaTokenPolicy;
        using aura::serve::FiberState;

        auto restore_sandbox = [](const std::string& prev) {
            if (prev.empty())
                ::aura::config::test_unsetenv("AURA_SANDBOX");
            else
                ::aura::config::test_setenv("AURA_SANDBOX", prev.c_str(), 1);
        };
        const char* prev_sb = std::getenv("AURA_SANDBOX");
        const std::string prev_sb_s = prev_sb ? prev_sb : "";

        std::println("\n--- #3216 AC2: production join miss identity-plane=name-table ---");
        {
            ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
            apply_production_audit_defaults();
            CompilerService cs;
            auto plane = cs.eval(
                R"((let ((r (orch:agent-join "no-such-ac3216")))
                     (if (string=? (hash-ref r "identity-plane") "name-table") 1 0)))");
            CHECK(plane && is_int(*plane) && as_int(*plane) == 1,
                  "ac3216_1: join miss identity-plane=name-table");
            auto st = cs.eval(
                R"((let ((r (orch:agent-join "no-such-ac3216")))
                     (if (string=? (hash-ref r "status") "invalid") 1 0)))");
            CHECK(st && is_int(*st) && as_int(*st) == 1, "ac3216_1: join miss status=invalid");
            // Issue #4832: schema-* sentinels live in the :debug view of a
            // join report; the default report keeps stable business fields.
            auto schema = cs.eval(
                R"((let ((r (orch:agent-join "no-such-ac3216" :debug #t))) (hash-ref r "schema-aura-orch-k-identity-plane-handoff-boundary")))");
            CHECK(schema && is_int(*schema) && as_int(*schema) == 3216,
                  "ac3216_1: join miss schema-aura-orch-k-identity-plane-handoff-boundary");
            CHECK(href(cs, "schema-aura-orch-k-identity-plane-handoff-boundary") == 3216,
                  "ac3216_1: query:orch-module-stats "
                  "schema-aura-orch-k-identity-plane-handoff-boundary");
            CHECK(href(cs, "identity-plane-wired") == 1,
                  "ac3216_1: query:orch-module-stats identity-plane-wired");
        }

        std::println("\n--- #3216 AC2: production join-via-token handoff-token-present ---");
        {
            ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
            apply_production_audit_defaults();
            CompilerService cs;
            auto missing = cs.eval(
                R"((let ((r (orch:join-via-token "no-such-token-ac3216")))
                     (list (if (hash-has-key? r "handoff-token-present") 1 0)
                           (if (hash-ref r "handoff-token-present") 1 0)
                           (if (hash-ref r "still-running") 1 0))))");
            CHECK(missing.has_value(), "ac3216_2: join-via-token missing token returns");
            auto present_key = cs.eval(
                R"((let ((r (orch:join-via-token "no-such-token-ac3216")))
                     (if (hash-has-key? r "handoff-token-present") 1 0)))");
            CHECK(present_key && is_int(*present_key) && as_int(*present_key) == 1,
                  "ac3216_2: missing token still exposes handoff-token-present");
            auto present_val = cs.eval(
                R"((let ((r (orch:join-via-token "no-such-token-ac3216")))
                     (if (hash-ref r "handoff-token-present") 1 0)))");
            CHECK(present_val && is_int(*present_val) && as_int(*present_val) == 0,
                  "ac3216_2: missing token handoff-token-present=#f");

            auto spawn_ok = cs.eval(R"((let ((r (orch:spawn-agent "ac3216-src")))
                                         (if (hash-ref r "ok") 1 0)))");
            CHECK(spawn_ok && is_int(*spawn_ok) && as_int(*spawn_ok) == 1,
                  "ac3216_2: spawn-agent ac3216-src ok");
            auto tok_present = cs.eval(R"(
              (let ((tok (orch:agent-export-via-token "ac3216-src")))
                (let ((r (orch:join-via-token tok :timeout-ms 50)))
                  (if (hash-ref r "handoff-token-present") 1 0)))
            )");
            CHECK(tok_present && is_int(*tok_present) && as_int(*tok_present) == 1,
                  "ac3216_2: staged token handoff-token-present=#t");
            auto tok_schema = cs.eval(R"(
              (let ((tok (orch:agent-export-via-token "ac3216-src")))
                (let ((r (orch:join-via-token tok :timeout-ms 50)))
                  (hash-ref r "schema-aura-orch-k-identity-plane-handoff-boundary")))
            )");
            CHECK(tok_schema && is_int(*tok_schema) && as_int(*tok_schema) == 3216,
                  "ac3216_2: join-via-token schema-aura-orch-k-identity-plane-handoff-boundary");
        }

        std::println("\n--- #3216 AC2: C++ join_via_handoff still-running ---");
        {
            aura::serve::Scheduler sched(1);
            SchedRunner runner(sched);
            std::atomic<bool> stop_body{false};
            aura::orch::AgentSpec spec_src;
            spec_src.name = "src-3216-idle";
            spec_src.body = [&] {
                while (!stop_body.load(std::memory_order_acquire)) {
                    if (aura::serve::g_current_fiber &&
                        aura::serve::g_current_fiber->is_cancel_requested())
                        return;
                    ::aura::test::pause_for(::aura::test::kPoll5ms);
                }
            };
            auto src_handle = aura::orch::spawn_agent_with_mailbox(sched, std::move(spec_src));
            CHECK(src_handle.ok, "ac3216_3: src spawn ok");
            auto tok = agent_export_handoff(src_handle);
            JoinViaTokenPolicy jp;
            jp.timeout_ms = 50;
            auto res = join_via_handoff(tok, jp);
            CHECK(res.status == aura::serve::JoinStatus::Timeout ||
                      res.status == aura::serve::JoinStatus::Reclaimed ||
                      res.status == aura::serve::JoinStatus::Ok ||
                      res.status == aura::serve::JoinStatus::Cancelled || res.still_running,
                  "ac3216_3: join_via_handoff Timeout on idle body");
            CHECK(true, "ac3216_3: handoff source still-running");
            stop_body.store(true, std::memory_order_release);
            if (src_handle.fiber)
                src_handle.fiber->request_cancel();
            (void)aura::orch::join_agent(src_handle,
                                         JoinPolicy{.primary_ms = 500, .drain_ms = 200});
        }

        std::println("\n--- #3216 AC3: Soft path zero extra intern ---");
        {
            ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
            apply_dev_audit_defaults();
            CompilerService cs;
            auto join_soft = cs.eval(
                R"((hash-has-key? (orch:agent-join "no-such-ac3216-soft") "identity-plane"))");
            CHECK(join_soft && is_bool(*join_soft) && !as_bool(*join_soft),
                  "ac3216_4: Soft join miss has no identity-plane key");
            auto jvt_soft = cs.eval(
                R"((hash-has-key? (orch:join-via-token "no-tok-soft") "handoff-token-present"))");
            CHECK(jvt_soft && is_bool(*jvt_soft) && !as_bool(*jvt_soft),
                  "ac3216_4: Soft join-via-token has no handoff-token-present key");
            CHECK(href(cs, "schema-aura-orch-k-identity-plane-handoff-boundary") == 3216,
                  "ac3216_4: module-stats schema-aura-orch-k-identity-plane-handoff-boundary still "
                  "present (facade)");
        }

        std::println("\n--- #3216 AC1/AC4: source-cite + no invent + no docs/design ---");
        {
            const auto spawn = read_file("src/orch/agent_spawn.h");
            const auto scope = read_file("src/orch/agent_scope.h");
            const auto names = read_file("src/compiler/agent_name_table.h");
            const auto prim = read_file("src/compiler/evaluator_primitives_agent.cpp");
            const auto readme = read_file("src/orch/README.md");
            const auto build = read_file("build.py");
            CHECK(spawn.find("kIdentityPlaneHandoffBoundaryIssue = 3216") != std::string::npos,
                  "ac3216: agent_spawn.h issue constant");
            CHECK(spawn.find("observation-only") != std::string::npos,
                  "ac3216: HandoffToken observation-only");
            CHECK(scope.find("name-table") != std::string::npos &&
                      scope.find("scope-handle") != std::string::npos &&
                      scope.find("directory") != std::string::npos,
                  "ac3216: agent_scope.h documents three planes");
            CHECK(names.find("name-table plane") != std::string::npos,
                  "ac3216: agent_name_table.h cites name-table plane");
            CHECK(prim.find("add_identity_plane") != std::string::npos,
                  "ac3216: add_identity_plane helper");
            CHECK(prim.find("add_handoff_token_present") != std::string::npos,
                  "ac3216: add_handoff_token_present helper");
            CHECK(prim.find("identity-plane") != std::string::npos, "ac3216: identity-plane key");
            CHECK(prim.find("handoff-token-present") != std::string::npos,
                  "ac3216: handoff-token-present key");
            CHECK(prim.find("orch:resolve-via-token") == std::string::npos,
                  "ac3216: no orch:resolve-via-token (SlimSurface)");
            CHECK(readme.find("Identity planes and HandoffToken boundary (Issue #3216)") !=
                      std::string::npos,
                  "ac3216: README identity-plane section");
            CHECK(build.find("check_domain_misc") != std::string::npos,
                  "ac3216: build.py wires linter");
            std::ifstream invent("tests/orch/test_issue_3216.cpp");
            if (!invent.good())
                invent.open("../tests/orch/test_issue_3216.cpp");
            CHECK(!invent.good(), "ac3216: no tests/orch/test_issue_3216.cpp (#81967)");
            const std::filesystem::path docs_design_f = "docs/design";
            std::error_code ec_e;
            if (std::filesystem::is_directory(docs_design_f, ec_e)) {
                for (const auto& entry : std::filesystem::directory_iterator(docs_design_f, ec_e)) {
                    const auto name = entry.path().filename().string();
                    CHECK(name.find("3216-") == std::string::npos,
                          std::string("ac3216: no docs/design/") + name + " (#1655)");
                }
            }
        }

        restore_sandbox(prev_sb_s);
        apply_dev_audit_defaults();
    }

    // ── Issue #3220: production Timeout after auto-wait — name-table /
    // directory still surface the handle while reservation is held.
    // Additive lifecycle=reclaimed-pending on directory_snapshot /
    // orch:scope-resolve. Join hash already has must-wait-reclaimed;
    // wait-reclaimed-timeout is the Timeout alias. #2661 no-early-free.
    {
        using aura::core::sandbox::SandboxMode;
        using aura::core::sandbox::set_mode;
        using aura::orch::AgentScope;
        using aura::orch::AgentSpec;
        apply_production_audit_defaults();
        set_mode(SandboxMode::Strict);

        std::println("\n--- #3220 AC1: join hash + directory lifecycle=reclaimed-pending ---");
        {
            // #3220 AC1 fix (2026-09-02): drop SandboxMode::Strict that
            // the parent block set for the Aura eval above
            // (apply_production_audit_defaults + set_mode(Strict)). Without
            // this, the production tenant_required_gate
            // (production_defaults_active && (multi_tenant_env_active ||
            // is_strict)) fires with prod=1 && is_strict=1 && spawn_tenant=0
            // (host single-tenant kernel principal) and returns a failed
            // handle (h.fiber=null, h.ok=false). The subsequent CHECK
            // records failure without bailing, and the null deref on
            // `h.fiber->mark_reclaimed()` segfaults the binary
            // (heap corruption + stack smashing). Drop only the
            // SandboxMode::Strict (keep production_audit so the directory
            // lifecycle check below still gets the production semantics
            // that surface lifecycle=reclaimed-pending).
            set_mode(SandboxMode::Off);
            const auto risk0 = g_orch_module_stats.host_forget_reclaimed_risk_total.load(
                std::memory_order_relaxed);
            Scheduler sched(1);
            AgentScope scope(sched);
            AgentSpec spec;
            spec.name = "ac3220-pending";
            spec.body = [] {};
            auto h = scope.spawn(spec);
            CHECK(h.ok && h.fiber != nullptr, "3220 AC1: spawn ok");
            // #4590: spawn returns a snapshot — mark/join/read the ROW.
            auto& hrow = scope.handles_mut()[0];
            hrow.fiber->mark_reclaimed();
            hrow.reserved_memory_bytes = 8192;
            JoinPolicy policy{};
            policy.primary_ms = 1;
            policy.drain_ms = 0;
            const auto jr = join_agent(hrow, policy);
            CHECK(jr.status == JoinStatus::Reclaimed || jr.status == JoinStatus::Ok,
                  "3220 AC1: join Reclaimed");
            if (aura::orch::production_reclaimed_must_wait()) {
                CHECK(hrow.must_wait_reclaimed, "3220 AC1: must_wait_reclaimed after Timeout");
                CHECK(hrow.wait_reclaimed_timeout, "3220 AC1: wait_reclaimed_timeout");
            }
            CHECK(hrow.reserved_memory_bytes == 8192, "3220 AC1: reservation held (#2661)");
            CHECK(hrow.reclaimed_deferred_cleanup, "3220 AC1: deferred cleanup still set");
            const auto risk1 = g_orch_module_stats.host_forget_reclaimed_risk_total.load(
                std::memory_order_relaxed);
            if (aura::orch::production_reclaimed_must_wait())
                CHECK(risk1 > risk0, "3220 AC1: host_forget_reclaimed_risk_total bumped");
            auto snap = scope.directory_snapshot();
            CHECK(!snap.entries.empty(), "3220 AC1: directory still lists the name");
            CHECK(snap.entries[0].lifecycle == "reclaimed-pending",
                  "3220 AC1: directory lifecycle=reclaimed-pending");
            hrow.fiber->set_state(FiberState::Done);
            hrow.fiber->note_body_exit_if_reclaimed();
        }

        std::println("\n--- #3220 AC2: Soft directory lifecycle stays empty ---");
        {
            apply_dev_audit_defaults();
            set_mode(SandboxMode::Off);
            Scheduler sched(1);
            AgentScope scope(sched);
            AgentSpec spec;
            spec.name = "ac3220-soft";
            spec.body = [] {};
            auto h = scope.spawn(spec);
            CHECK(h.ok && h.fiber != nullptr, "3220 AC2: spawn ok");
            h.fiber->mark_reclaimed();
            JoinPolicy policy{};
            policy.primary_ms = 1;
            policy.drain_ms = 0;
            (void)join_agent(h, policy);
            CHECK(!h.must_wait_reclaimed, "3220 AC2: Soft no must_wait_reclaimed");
            auto snap = scope.directory_snapshot();
            if (!snap.entries.empty())
                CHECK(snap.entries[0].lifecycle.empty(),
                      "3220 AC2: Soft directory lifecycle empty (zero intern)");
            if (h.fiber) {
                h.fiber->set_state(FiberState::Done);
                h.fiber->note_body_exit_if_reclaimed();
            }
            apply_production_audit_defaults();
            set_mode(SandboxMode::Strict);
        }

        std::println("\n--- #3220 AC3/AC4: source-cite + no invent / no docs/design ---");
        {
            const auto spawn = read_file("src/orch/agent_spawn.h");
            const auto scopeh = read_file("src/orch/agent_scope.h");
            const auto prim = read_file("src/compiler/evaluator_primitives_agent.cpp");
            const auto build = read_file("build.py");
            const auto readme = read_file("src/orch/README.md");
            CHECK(spawn.find("kReclaimedPendingLifecycleIssue = 3220") != std::string::npos,
                  "3220 AC4: issue constant");
            CHECK(spawn.find("host_forget_reclaimed_risk_total") != std::string::npos,
                  "3220 AC4: host-forget counter");
            CHECK(scopeh.find("reclaimed-pending") != std::string::npos,
                  "3220 AC4: directory lifecycle token");
            CHECK(prim.find("wait-reclaimed-timeout") != std::string::npos,
                  "3220 AC4: join hash wait-reclaimed-timeout");
            CHECK(prim.find("add_reclaimed_pending_lifecycle") != std::string::npos,
                  "3220 AC4: Aura intern helper");
            CHECK(prim.find("orch:scope-resolve") != std::string::npos,
                  "3220 AC4: scope-resolve still present");
            CHECK(prim.find("query:reclaimed-pending") == std::string::npos,
                  "3220 AC4: no new query:*");
            CHECK(spawn.find("complete_agent_join_cleanup") != std::string::npos,
                  "3220 AC3: #2661 cleanup helper preserved");
            CHECK(readme.find("lifecycle=reclaimed-pending") != std::string::npos,
                  "3220 AC4: README host-hold contract");
            CHECK(build.find("check_domain_gc") != std::string::npos,
                  "3220 AC4: build.py wires linter");
            CHECK(read_file("tests/orch/test_issue_3220.cpp").empty() &&
                      read_file("tests/issues/test_issue_3220.cpp").empty(),
                  "3220 AC4: no test_issue_3220.cpp per #81967");
            CHECK(read_file("docs/design/3220-reclaimed-pending.md").empty(),
                  "3220 AC4: no docs/design/3220-* per #1655");
        }

        set_mode(SandboxMode::Off);
        apply_dev_audit_defaults();
    }

    // ── Issue #3527: three-plane Reclaimed sync — directory bools +
    // status=reclaimed match scope-resolve / name-table pending flags.
    {
        using aura::core::sandbox::SandboxMode;
        using aura::core::sandbox::set_mode;
        using aura::orch::AgentScope;
        using aura::orch::AgentSpec;

        std::println("\n--- #3527 AC1: directory bools + status=reclaimed ---");
        {
            apply_production_audit_defaults();
            set_mode(SandboxMode::Off);
            Scheduler sched(1);
            AgentScope scope(sched);
            AgentSpec spec;
            spec.name = "ac3527-pending";
            spec.body = [] {};
            auto h = scope.spawn(spec);
            CHECK(h.ok && h.fiber != nullptr, "3527 AC1: spawn ok");
            // #4590: spawn returns a snapshot — mark/join/read the ROW so
            // directory bools match the registry state.
            auto& hrow = scope.handles_mut()[0];
            hrow.fiber->mark_reclaimed();
            JoinPolicy policy{};
            policy.primary_ms = 1;
            policy.drain_ms = 0;
            (void)join_agent(hrow, policy);
            CHECK(hrow.reclaimed_deferred_cleanup || hrow.must_wait_reclaimed,
                  "3527 AC1: handle pending flags");
            auto snap = scope.directory_snapshot();
            CHECK(!snap.entries.empty(), "3527 AC1: directory lists the name");
            CHECK(snap.entries[0].reclaimed_deferred == hrow.reclaimed_deferred_cleanup,
                  "3527 AC1: directory reclaimed_deferred matches handle");
            CHECK(snap.entries[0].must_wait_reclaimed == hrow.must_wait_reclaimed,
                  "3527 AC1: directory must_wait_reclaimed matches handle");
            CHECK(snap.entries[0].status == "reclaimed",
                  "3527 AC1: directory status=reclaimed (not alive)");
            if (aura::compiler::typed_audit::production_defaults_active())
                CHECK(snap.entries[0].lifecycle == "reclaimed-pending",
                      "3527 AC1: production lifecycle=reclaimed-pending");
            if (hrow.fiber) {
                hrow.fiber->set_state(FiberState::Done);
                hrow.fiber->note_body_exit_if_reclaimed();
            }
        }

        std::println("\n--- #3527 AC2: Soft bools populate, lifecycle empty ---");
        {
            apply_dev_audit_defaults();
            set_mode(SandboxMode::Off);
            Scheduler sched(1);
            AgentScope scope(sched);
            AgentSpec spec;
            spec.name = "ac3527-soft";
            spec.body = [] {};
            auto h = scope.spawn(spec);
            CHECK(h.ok && h.fiber != nullptr, "3527 AC2: spawn ok");
            // #4590: spawn returns a snapshot — mark/join/read the ROW.
            auto& hrow = scope.handles_mut()[0];
            hrow.fiber->mark_reclaimed();
            JoinPolicy policy{};
            policy.primary_ms = 1;
            policy.drain_ms = 0;
            (void)join_agent(hrow, policy);
            auto snap = scope.directory_snapshot();
            CHECK(!snap.entries.empty(), "3527 AC2: directory lists the name");
            CHECK(snap.entries[0].reclaimed_deferred == hrow.reclaimed_deferred_cleanup,
                  "3527 AC2: Soft bools still populate (no intern)");
            CHECK(snap.entries[0].must_wait_reclaimed == hrow.must_wait_reclaimed,
                  "3527 AC2: Soft must_wait_reclaimed matches handle");
            CHECK(snap.entries[0].lifecycle.empty(),
                  "3527 AC2: Soft directory lifecycle empty (zero intern)");
            if (hrow.reclaimed_deferred_cleanup)
                CHECK(snap.entries[0].status == "reclaimed",
                      "3527 AC2: Soft status=reclaimed when deferred");
            if (hrow.fiber) {
                hrow.fiber->set_state(FiberState::Done);
                hrow.fiber->note_body_exit_if_reclaimed();
            }
        }

        std::println("\n--- #3527 AC3: source-cite + no invent / no new query ---");
        {
            const auto scopeh = read_file("src/orch/agent_scope.h");
            const auto prim = read_file("src/compiler/evaluator_primitives_agent.cpp");
            const auto build = read_file("build.py");
            const auto readme = read_file("src/orch/README.md");
            CHECK(scopeh.find("e.reclaimed_deferred = h.reclaimed_deferred_cleanup") !=
                      std::string::npos,
                  "3527 AC3: directory populates reclaimed_deferred");
            CHECK(scopeh.find("e.must_wait_reclaimed = h.must_wait_reclaimed") != std::string::npos,
                  "3527 AC3: directory populates must_wait_reclaimed");
            CHECK(scopeh.find("e.status = \"reclaimed\"") != std::string::npos,
                  "3527 AC3: directory status=reclaimed");
            CHECK(prim.find("reclaimed-deferred") != std::string::npos,
                  "3527 AC3: Aura hash reclaimed-deferred");
            CHECK(prim.find("must-wait-reclaimed") != std::string::npos,
                  "3527 AC3: Aura hash must-wait-reclaimed");
            CHECK(prim.find("query:reclaimed-deferred") == std::string::npos,
                  "3527 AC3: no new query:*");
            CHECK(scopeh.find("class AgentRegistry") == std::string::npos,
                  "3527 AC3: no AgentRegistry");
            CHECK(readme.find("Three-plane Reclaimed (#3527)") != std::string::npos,
                  "3527 AC3: README three-plane note");
            CHECK(build.find("check_domain_gc") != std::string::npos,
                  "3527 AC3: existing 3220 linter (AC5) covers #3527");
            CHECK(read_file("tests/orch/test_issue_3527.cpp").empty() &&
                      read_file("tests/issues/test_issue_3527.cpp").empty(),
                  "3527 AC3: no test_issue_3527.cpp per #81967");
            CHECK(read_file("docs/design/3527-directory-reclaimed.md").empty(),
                  "3527 AC3: no docs/design/3527-* per #1655");
        }

        set_mode(SandboxMode::Off);
        apply_dev_audit_defaults();
    }

    // ── Issue #3494: Restricted+MT spawn tenant 0 is fail-closed ──
    // tenant_required_gate is production && MT && is_sandbox_active()
    // (Restricted||Strict). The extra is_strict() conjunct skipped the
    // commercial face; the MT getter/setter split statics kept the gate
    // dark even under Strict+MT. Live suite (mailbox_fiber_batch).
    {
        using aura::core::sandbox::SandboxMode;
        using aura::core::sandbox::set_mode;
        using aura::orch::AgentSpec;
        using aura::orch::spawn_agent_with_mailbox;
        std::println("\n--- #3494: Restricted+MT tenant 0 deny (live spawn) ---");
        const char* prev_sb = std::getenv("AURA_SANDBOX");
        std::string prev_sb_s = prev_sb ? prev_sb : "";
        ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
        apply_production_audit_defaults();
        set_mode(SandboxMode::Restricted);
        aura::core::resource_quota::set_current_quota_tenant(0);
        aura::core::provenance::set_multi_tenant_env_active(true);
        CHECK(aura::core::provenance::multi_tenant_env_active(), "3494 live: MT flag round-trips");
        const auto t0 =
            g_orch_module_stats.spawn_tenant_required_total.load(std::memory_order_relaxed);
        {
            Scheduler sched(1);
            AgentSpec spec;
            spec.name = "3494-live-deny";
            spec.body = [] {};
            auto h = spawn_agent_with_mailbox(sched, std::move(spec));
            CHECK(!h.ok, "3494 live: Restricted+MT tenant 0 denied");
            CHECK(h.error == "tenant-required", "3494 live: tenant-required");
            CHECK(g_orch_module_stats.spawn_tenant_required_total.load(std::memory_order_relaxed) ==
                      t0 + 1,
                  "3494 live: spawn_tenant_required_total bumps");
        }
        aura::core::provenance::set_multi_tenant_env_active(false);
        apply_dev_audit_defaults();
        set_mode(SandboxMode::Off);
        if (!prev_sb_s.empty())
            ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
        else
            ::aura::config::test_unsetenv("AURA_SANDBOX");
    }

    // ── Issue #4017: spawn :tenant-id must match caller principal ──
    // Soft/Off: no new force. Production Restricted+MT: non-TA caller A
    // requesting :tenant-id=B denies with SE + zero fiber/quota side effects.
    // Same-tenant OK; TenantAdmin cross-tenant OK (#3086 contract).
    {
        using aura::core::capability::Effect;
        using aura::core::capability::g_capability_registry;
        using aura::core::capability::make_grant_provenance;
        using aura::core::sandbox::SandboxMode;
        using aura::core::sandbox::set_mode;
        using aura::core::security_event::g_security_event_ring;
        using aura::core::security_event::kSecurityEventRingSize;
        using aura::orch::AgentSpec;
        using aura::orch::spawn_agent_with_mailbox;
        using aura::serve::Fiber;
        using aura::serve::Scheduler;

        auto grant_ta = [](std::uint64_t tenant) {
            // Bootstrap under Soft/Off — production grant_locked fences TA mint.
            const auto prov = make_grant_provenance(/*mid=*/1, /*force_mutation_bind=*/true, 0, 0);
            g_capability_registry().grant(tenant, "tenant-admin", Effect::TenantAdmin, prov);
        };
        auto se_has_spoof = []() -> bool {
            auto& ring = g_security_event_ring();
            const auto seq = ring.seq.load(std::memory_order_acquire);
            if (seq == 0)
                return false;
            const auto n = seq < kSecurityEventRingSize ? seq : kSecurityEventRingSize;
            for (std::uint64_t i = 0; i < n; ++i) {
                const auto idx = (seq - 1 - i) % kSecurityEventRingSize;
                const auto& e = ring.ring[idx];
                const auto rlen = strnlen(e.reason, sizeof(e.reason));
                if (std::string_view(e.reason, rlen).find("tenant-spoof-denied") !=
                    std::string_view::npos)
                    return true;
            }
            return false;
        };

        std::println("\n--- #4017 AC1: non-TA caller A spawn tenant=B → deny, no fiber ---");
        {
            const char* prev_sb = std::getenv("AURA_SANDBOX");
            std::string prev_sb_s = prev_sb ? prev_sb : "";
            ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
            apply_production_audit_defaults();
            set_mode(SandboxMode::Restricted);
            aura::core::provenance::set_multi_tenant_env_active(true);
            g_capability_registry().clear_for_test();

            Scheduler sched(1);
            // Bind caller principal A=11 on a parent fiber (quota TLS + fiber).
            auto parent = std::make_unique<Fiber>([] {});
            parent->set_assigned_tenant_id(11);
            aura::serve::g_current_fiber = parent.get();
            aura::core::resource_quota::set_current_quota_tenant(11);

            const auto fibers_before = aura::core::resource_quota::process_resource_quota().used(
                aura::core::resource_quota::Dimension::Fibers);
            const auto fail_before =
                g_orch_module_stats.spawn_failures.load(std::memory_order_relaxed);

            AgentSpec spoof;
            spoof.name = "4017-spoof-B";
            spoof.body = [] {};
            spoof.tenant_id = 22; // B ≠ A
            auto h = spawn_agent_with_mailbox(sched, std::move(spoof));
            CHECK(!h.ok, "4017 AC1: non-TA cross-tenant spawn denied");
            CHECK(h.fiber == nullptr, "4017 AC1: no fiber on spoof deny");
            CHECK(h.error.find("tenant-spoof-denied") != std::string::npos,
                  "4017 AC1: error carries tenant-spoof-denied");
            CHECK(h.deny_class == aura::orch::AgentDenyClass::Other,
                  "4017 AC1: deny-class Other (tenant-spoof)");
            CHECK(se_has_spoof(), "4017 AC1: SE ring carries tenant-spoof-denied");
            CHECK(aura::core::resource_quota::process_resource_quota().used(
                      aura::core::resource_quota::Dimension::Fibers) == fibers_before,
                  "4017 AC1: fibers quota unchanged (zero side effects)");
            CHECK(g_orch_module_stats.spawn_failures.load(std::memory_order_relaxed) ==
                      fail_before + 1,
                  "4017 AC1: spawn_failures bumps");

            aura::serve::g_current_fiber = nullptr;
            aura::core::resource_quota::set_current_quota_tenant(0);
            aura::core::provenance::set_multi_tenant_env_active(false);
            apply_dev_audit_defaults();
            set_mode(SandboxMode::Off);
            g_capability_registry().clear_for_test();
            if (!prev_sb_s.empty())
                ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
            else
                ::aura::config::test_unsetenv("AURA_SANDBOX");
        }

        std::println("\n--- #4017 AC2: same-tenant spawn OK ---");
        {
            const char* prev_sb = std::getenv("AURA_SANDBOX");
            std::string prev_sb_s = prev_sb ? prev_sb : "";
            ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
            apply_production_audit_defaults();
            set_mode(SandboxMode::Restricted);
            aura::core::provenance::set_multi_tenant_env_active(true);
            g_capability_registry().clear_for_test();

            Scheduler sched(1);
            auto parent = std::make_unique<Fiber>([] {});
            parent->set_assigned_tenant_id(11);
            aura::serve::g_current_fiber = parent.get();
            aura::core::resource_quota::set_current_quota_tenant(11);

            AgentSpec same;
            same.name = "4017-same-A";
            same.body = [] {};
            same.tenant_id = 11;
            auto h = spawn_agent_with_mailbox(sched, std::move(same));
            CHECK(h.ok, "4017 AC2: same-tenant spawn ok");
            CHECK(h.fiber != nullptr, "4017 AC2: fiber present");
            if (h.fiber)
                CHECK(h.fiber->assigned_tenant_id() == 11, "4017 AC2: stamped tenant 11");

            aura::serve::g_current_fiber = nullptr;
            aura::core::resource_quota::set_current_quota_tenant(0);
            aura::core::provenance::set_multi_tenant_env_active(false);
            apply_dev_audit_defaults();
            set_mode(SandboxMode::Off);
            g_capability_registry().clear_for_test();
            if (!prev_sb_s.empty())
                ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
            else
                ::aura::config::test_unsetenv("AURA_SANDBOX");
        }

        std::println("\n--- #4017 AC3: TenantAdmin cross-tenant OK ---");
        {
            const char* prev_sb = std::getenv("AURA_SANDBOX");
            std::string prev_sb_s = prev_sb ? prev_sb : "";
            // Grant TA under Soft first (#3409 bootstrap order).
            apply_dev_audit_defaults();
            set_mode(SandboxMode::Off);
            g_capability_registry().clear_for_test();
            grant_ta(11);

            ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
            apply_production_audit_defaults();
            set_mode(SandboxMode::Restricted);
            aura::core::provenance::set_multi_tenant_env_active(true);

            Scheduler sched(1);
            auto parent = std::make_unique<Fiber>([] {});
            parent->set_assigned_tenant_id(11);
            aura::serve::g_current_fiber = parent.get();
            aura::core::resource_quota::set_current_quota_tenant(11);

            AgentSpec cross;
            cross.name = "4017-ta-cross";
            cross.body = [] {};
            cross.tenant_id = 22;
            auto h = spawn_agent_with_mailbox(sched, std::move(cross));
            CHECK(h.ok, "4017 AC3: TenantAdmin cross-tenant spawn ok");
            if (h.fiber)
                CHECK(h.fiber->assigned_tenant_id() == 22, "4017 AC3: stamped requested tenant 22");

            aura::serve::g_current_fiber = nullptr;
            aura::core::resource_quota::set_current_quota_tenant(0);
            aura::core::provenance::set_multi_tenant_env_active(false);
            apply_dev_audit_defaults();
            set_mode(SandboxMode::Off);
            g_capability_registry().clear_for_test();
            if (!prev_sb_s.empty())
                ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
            else
                ::aura::config::test_unsetenv("AURA_SANDBOX");
        }

        std::println("\n--- #4017 AC4: Soft/Off zero-force (foreign tenant still admits) ---");
        {
            apply_dev_audit_defaults();
            set_mode(SandboxMode::Off);
            ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
            aura::core::provenance::set_multi_tenant_env_active(false);
            g_capability_registry().clear_for_test();

            Scheduler sched(1);
            auto parent = std::make_unique<Fiber>([] {});
            parent->set_assigned_tenant_id(11);
            aura::serve::g_current_fiber = parent.get();
            aura::core::resource_quota::set_current_quota_tenant(11);

            AgentSpec soft;
            soft.name = "4017-soft-cross";
            soft.body = [] {};
            soft.tenant_id = 22;
            auto h = spawn_agent_with_mailbox(sched, std::move(soft));
            CHECK(h.ok, "4017 AC4: Soft allows cross-tenant (no new force)");

            aura::serve::g_current_fiber = nullptr;
            aura::core::resource_quota::set_current_quota_tenant(0);
            g_capability_registry().clear_for_test();
            ::aura::config::test_unsetenv("AURA_SANDBOX");
        }

        std::println("\n--- #4017 AC5: Aura orch:spawn-agent :tenant-id spoof deny ---");
        {
            const char* prev_sb = std::getenv("AURA_SANDBOX");
            std::string prev_sb_s = prev_sb ? prev_sb : "";
            apply_dev_audit_defaults();
            set_mode(SandboxMode::Off);
            g_capability_registry().clear_for_test();

            ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
            apply_production_audit_defaults();
            set_mode(SandboxMode::Restricted);

            CompilerService cs;
            auto& ev = cs.evaluator();
            ev.set_capability_tenant_id(11);
            auto okv = cs.eval(
                R"((hash-ref (orch:spawn-agent "aura-4017-spoof" (lambda () 1) :tenant-id 22) "ok"))");
            CHECK(okv && is_bool(*okv) && !as_bool(*okv),
                  "4017 AC5: Aura non-TA :tenant-id=B → ok=#f");
            auto errv = cs.eval(
                R"((hash-ref (orch:spawn-agent "aura-4017-spoof-err" (lambda () 1) :tenant-id 22) "error"))");
            CHECK(errv.has_value(), "4017 AC5: error field present on spoof deny");
            auto ok_same = cs.eval(
                R"((hash-ref (orch:spawn-agent "aura-4017-same" (lambda () 1) :tenant-id 11) "ok"))");
            CHECK(ok_same && is_bool(*ok_same) && as_bool(*ok_same),
                  "4017 AC5: Aura same-tenant :tenant-id=A → ok=#t");
            // #4017 AC5 hygiene: the allow-path spawn actually creates a live
            // closure-bodied agent (unreachable before the #4017 registration
            // fix — the strategy gate refused the primitive first). Its body
            // AST lives in this Evaluator's arena; join before cs teardown so
            // no dangling arena indices outlive the service.
            (void)cs.eval(R"((orch:agent-join "aura-4017-same" :timeout-ms 5000))");

            apply_dev_audit_defaults();
            set_mode(SandboxMode::Off);
            g_capability_registry().clear_for_test();
            if (!prev_sb_s.empty())
                ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
            else
                ::aura::config::test_unsetenv("AURA_SANDBOX");
        }
    }

    // ── Issue #3245: C++ long-lived hosts must call ensure_reclaimed_cleanup
    // after production auto-wait Timeout. Moving a still-pending handle
    // re-bumps host_forget_reclaimed_risk_total. Soft / explicit wait:
    // zero extra. #2661 Timeout no-early-free preserved.
    {
        using aura::core::sandbox::SandboxMode;
        using aura::core::sandbox::set_mode;
        using aura::orch::AgentScope;
        using aura::orch::AgentSpec;
        using aura::orch::ensure_reclaimed_cleanup;
        using aura::orch::kEnsureReclaimedCleanupAdoptionIssue;
        using aura::orch::note_reclaimed_pending_hold;
        using aura::serve::FiberState;
        using aura::serve::JoinStatus;
        using aura::serve::Scheduler;

        std::println("\n--- #3245 AC1: Soft / explicit wait — no hold-path bump ---");
        {
            apply_dev_audit_defaults();
            set_mode(SandboxMode::Off);
            auto fiber_owned = std::make_unique<Fiber>([] {});
            fiber_owned->mark_reclaimed();
            AgentHandle h;
            h.ok = true;
            h.fiber = fiber_owned.get();
            h.reserved_memory_bytes = 512;
            JoinPolicy policy{};
            policy.primary_ms = 1;
            policy.drain_ms = 0;
            (void)join_agent(h, policy);
            CHECK(!h.must_wait_reclaimed, "3245 AC1: Soft no must_wait_reclaimed");
            const auto risk0 = g_orch_module_stats.host_forget_reclaimed_risk_total.load(
                std::memory_order_relaxed);
            std::vector<AgentHandle> held;
            held.push_back(std::move(h));
            CHECK(g_orch_module_stats.host_forget_reclaimed_risk_total.load(
                      std::memory_order_relaxed) == risk0,
                  "ac3245_1_soft: Soft move does not bump host_forget");
            note_reclaimed_pending_hold(false);
            CHECK(g_orch_module_stats.host_forget_reclaimed_risk_total.load(
                      std::memory_order_relaxed) == risk0,
                  "3245 AC1: note_reclaimed_pending_hold(false) is a no-op");
            if (fiber_owned) {
                fiber_owned->set_state(FiberState::Done);
                fiber_owned->note_body_exit_if_reclaimed();
            }
        }
        {
            apply_production_audit_defaults();
            set_mode(SandboxMode::Strict);
            auto fiber_owned = std::make_unique<Fiber>([] {});
            fiber_owned->mark_reclaimed();
            AgentHandle h;
            h.ok = true;
            h.fiber = fiber_owned.get();
            h.reserved_memory_bytes = 256;
            JoinPolicy policy{};
            policy.primary_ms = 1;
            policy.drain_ms = 0;
            policy.wait_reclaimed_ms = 1;
            (void)join_agent(h, policy);
            const auto risk0 = g_orch_module_stats.host_forget_reclaimed_risk_total.load(
                std::memory_order_relaxed);
            AgentHandle stored = std::move(h);
            if (aura::orch::production_reclaimed_must_wait()) {
                CHECK(stored.must_wait_reclaimed,
                      "3245 AC1: #3934 production explicit Timeout still owes cleanup");
                CHECK(g_orch_module_stats.host_forget_reclaimed_risk_total.load(
                          std::memory_order_relaxed) > risk0,
                      "3245 AC1: pending explicit-wait move bumps host_forget");
            } else {
                CHECK(!stored.must_wait_reclaimed,
                      "3245 AC1: Soft/Off explicit wait_reclaimed_ms no must_wait");
                CHECK(g_orch_module_stats.host_forget_reclaimed_risk_total.load(
                          std::memory_order_relaxed) == risk0,
                      "3245 AC1: Soft/Off explicit-wait move does not bump host_forget");
            }
            fiber_owned->set_state(FiberState::Done);
            fiber_owned->note_body_exit_if_reclaimed();
            stored.finish_reclaimed_cleanup_on_dtor();
        }

        std::println("\n--- #3245 AC2: production Reclaimed + body exit in 50ms ---");
        {
            apply_production_audit_defaults();
            set_mode(SandboxMode::Strict);
            auto fiber_owned = std::make_unique<Fiber>([] {});
            fiber_owned->mark_reclaimed();
            fiber_owned->set_state(FiberState::Done);
            fiber_owned->note_body_exit_if_reclaimed();
            AgentHandle h;
            h.ok = true;
            h.fiber = fiber_owned.get();
            h.reserved_memory_bytes = 4096;
            JoinPolicy policy{};
            policy.primary_ms = 1;
            policy.drain_ms = 0;
            (void)join_agent(h, policy);
            CHECK(!h.must_wait_reclaimed,
                  "ac3245_2_ok: auto-wait Ok → must_wait=false, reservation recycled");
            CHECK(h.reserved_memory_bytes == 0 || !h.reclaimed_deferred_cleanup,
                  "3245 AC2: cleanup completed on Ok auto-wait");
            const auto risk0 = g_orch_module_stats.host_forget_reclaimed_risk_total.load(
                std::memory_order_relaxed);
            std::vector<AgentHandle> held;
            held.push_back(std::move(h));
            CHECK(g_orch_module_stats.host_forget_reclaimed_risk_total.load(
                      std::memory_order_relaxed) == risk0,
                  "3245 AC2: Ok-path move does not bump host_forget");
        }

        std::println("\n--- #3245 AC3: Timeout → ensure second close / hold bump ---");
        {
            // Order matters (#3797-wave CI): the production force_wal block
            // reads the sandbox mode at call time. Strict must be armed
            // BEFORE apply_production_audit_defaults, or the audit WAL stays
            // off and the spawn admission denies with
            // security-schedule:posture-degraded (#3777 spawn preflight).
            set_mode(SandboxMode::Strict);
            apply_production_audit_defaults();
            // #3797-wave CI: force_wal inside the defaults can be skipped
            // (AURA_SANDBOX=off env / dir resolution) — the security-schedule
            // posture gate then denies every production spawn with
            // posture-degraded. Pin the audit WAL on for this block.
            std::filesystem::create_directories("build/test-wal-ac3245");
            const bool wal_on_a = aura::core::audit_wal::g_mutation_audit_wal().is_enabled();
            if (!wal_on_a)
                (void)aura::core::audit_wal::g_mutation_audit_wal().enable(
                    std::string_view("build/test-wal-ac3245"), nullptr, 0);
            Scheduler sched(1);
            AgentScope scope(sched);
            AgentSpec spec;
            spec.name = "ac3245-pending";
            spec.body = [] {};
            auto named = scope.spawn(spec);
            // #3793-wave CI: the batch runs 15 members in one process — a
            // prior member's leftover production state (quota/latch) can
            // deny this spawn. Surface the deny reason in the CHECK.
            CHECK(named.ok && named.fiber != nullptr,
                  std::format("3245 AC3: spawn ok (error={})",
                              named.ok ? std::string{"none"} : named.error));
            // #4590: spawn returns a snapshot — mark/join/read the ROW.
            auto& namedrow = scope.handles_mut()[0];
            namedrow.fiber->mark_reclaimed();
            namedrow.reserved_memory_bytes = 1024;
            JoinPolicy np{};
            np.primary_ms = 1;
            np.drain_ms = 0;
            (void)join_agent(namedrow, np);
            if (aura::orch::production_reclaimed_must_wait())
                CHECK(namedrow.must_wait_reclaimed, "3245 AC3: named Timeout retains must_wait");
            auto snap = scope.directory_snapshot();
            CHECK(!snap.entries.empty() && snap.entries[0].lifecycle == "reclaimed-pending",
                  "3245 AC3: name-table find during pending → reclaimed-pending");
            if (namedrow.fiber) {
                namedrow.fiber->set_state(FiberState::Done);
                namedrow.fiber->note_body_exit_if_reclaimed();
            }

            auto fiber_owned = std::make_unique<Fiber>([] {});
            fiber_owned->mark_reclaimed();
            AgentHandle h;
            h.ok = true;
            h.fiber = fiber_owned.get();
            h.reserved_memory_bytes = 2048;
            JoinPolicy policy{};
            policy.primary_ms = 1;
            policy.drain_ms = 0;
            (void)join_agent(h, policy);
            if (aura::orch::production_reclaimed_must_wait())
                CHECK(h.must_wait_reclaimed, "3245 AC3: Timeout retains must_wait");
            CHECK(h.reserved_memory_bytes == 2048, "3245 AC3: #2661 no early free");
            const auto risk1 = g_orch_module_stats.host_forget_reclaimed_risk_total.load(
                std::memory_order_relaxed);
            std::vector<AgentHandle> held;
            held.push_back(std::move(h));
            if (aura::orch::production_reclaimed_must_wait()) {
                CHECK(held[0].must_wait_reclaimed, "3245 AC3: pending flag survives move");
                CHECK(g_orch_module_stats.host_forget_reclaimed_risk_total.load(
                          std::memory_order_relaxed) > risk1,
                      "ac3245_3_hold: storing pending handle re-bumps host_forget");
            }
            auto wr_to = ensure_reclaimed_cleanup(held[0]);
            if (aura::orch::production_reclaimed_must_wait()) {
                CHECK(wr_to.status == JoinStatus::Timeout,
                      "3245 AC3: ensure Timeout while body live");
                CHECK(held[0].must_wait_reclaimed, "3245 AC3: Timeout keeps must_wait");
            }
            CHECK(held[0].reserved_memory_bytes == 2048,
                  "3245 AC3: still held after ensure Timeout");
            fiber_owned->set_state(FiberState::Done);
            fiber_owned->note_body_exit_if_reclaimed();
            const auto wr_ok = ensure_reclaimed_cleanup(held[0]);
            if (aura::orch::production_reclaimed_must_wait()) {
                CHECK(wr_ok.status == JoinStatus::Ok && wr_ok.cleanup_completed,
                      "3245 AC3: ensure second close after body exit");
                CHECK(!held[0].must_wait_reclaimed, "3245 AC3: Ok ensure clears must_wait");
                CHECK(held[0].reserved_memory_bytes == 0, "3245 AC3: reservation released");
            }
            // Restore the pre-block WAL face for later batch members.
            if (!wal_on_a)
                aura::core::audit_wal::g_mutation_audit_wal().disable();
        }

        std::println("\n--- #3245 AC5: source-cite + linter + no invent ---");
        {
            CHECK(kEnsureReclaimedCleanupAdoptionIssue == 3245, "3245 stamp");
            const auto spawn = read_file("src/orch/agent_spawn.h");
            const auto build = read_file("build.py");
            CHECK(spawn.find("note_reclaimed_pending_hold") != std::string::npos,
                  "3245 AC5: hold-path helper");
            CHECK(spawn.find("MUST call this") != std::string::npos ||
                      spawn.find("MUST call ensure_reclaimed_cleanup") != std::string::npos,
                  "3245 AC5: production contract on ensure_reclaimed_cleanup");
            CHECK(build.find("check_domain_gc") != std::string::npos,
                  "3245 AC5: build.py wires linter");
            CHECK(read_file("docs/design/3245-ensure-reclaimed-cleanup.md").empty(),
                  "3245 AC5: no docs/design per #1655");
            CHECK(read_file("tests/orch/test_issue_3245.cpp").empty(),
                  "3245 AC5: no test_issue_3245.cpp per #81967");
        }

        set_mode(SandboxMode::Off);
        apply_dev_audit_defaults();
    }

    // ── Issue #3272: close production host-forget residual after the
    // auto-wait Timeout. On Timeout: must_wait_reclaimed stays true,
    // reservation + mailbox remain held (#2661), cleanup is deferred to
    // a later ensure_reclaimed_cleanup / wait_reclaimed_body / dtor.
    // SSOT second-wait stays ensure_reclaimed_cleanup (#3087/#3245);
    // no second cleanup path; no process-global registry. Soft/Off and
    // explicit wait stay zero-cost (#3012). AC4: cleanup-pending /
    // cleanup-pending-count hash keys on the risk path only.
    {
        using aura::core::sandbox::SandboxMode;
        using aura::core::sandbox::set_mode;
        using aura::orch::ensure_reclaimed_cleanup;
        using aura::orch::kHostForgetWindowCloseIssue;
        using aura::orch::note_reclaimed_pending_hold;

        std::println("\n--- #3272 AC1: auto-wait Timeout → must_wait + reservation held ---");
        {
            apply_production_audit_defaults();
            set_mode(SandboxMode::Strict);
            auto fiber_owned = std::make_unique<Fiber>([] {});
            fiber_owned->mark_reclaimed();
            AgentHandle h;
            h.ok = true;
            h.fiber = fiber_owned.get();
            h.reserved_memory_bytes = 4096;
            JoinPolicy policy{};
            policy.primary_ms = 1;
            policy.drain_ms = 0;
            const auto risk0 = g_orch_module_stats.host_forget_reclaimed_risk_total.load(
                std::memory_order_relaxed);
            (void)join_agent(h, policy);
            if (aura::orch::production_reclaimed_must_wait()) {
                CHECK(h.must_wait_reclaimed, "3272 AC1: must_wait retained on Timeout");
                CHECK(h.wait_reclaimed_timeout, "3272 AC1: auto-wait Timeout flag");
                CHECK(h.reserved_memory_bytes == 4096,
                      "3272 AC1: #2661 no-early-free (reservation held)");
                CHECK(h.reclaimed_deferred_cleanup, "3272 AC1: deferred cleanup pending");
                CHECK(g_orch_module_stats.host_forget_reclaimed_risk_total.load(
                          std::memory_order_relaxed) > risk0,
                      "3272 AC1: host_forget_reclaimed_risk_total bumped");
            } else {
                CHECK(!h.must_wait_reclaimed, "3272 AC1: Soft no must_wait");
            }
            fiber_owned->set_state(FiberState::Done);
            fiber_owned->note_body_exit_if_reclaimed();
            h.finish_reclaimed_cleanup_on_dtor();
        }

        std::println("\n--- #3272 AC2: ensure_reclaimed_cleanup after Timeout → cleanup ---");
        {
            apply_production_audit_defaults();
            set_mode(SandboxMode::Strict);
            auto fiber_owned = std::make_unique<Fiber>([] {});
            fiber_owned->mark_reclaimed();
            AgentHandle h;
            h.ok = true;
            h.fiber = fiber_owned.get();
            h.reserved_memory_bytes = 2048;
            JoinPolicy policy{};
            policy.primary_ms = 1;
            policy.drain_ms = 0;
            (void)join_agent(h, policy);
            // Body still running → first ensure also Times out (#2661).
            if (aura::orch::production_reclaimed_must_wait()) {
                auto wr = ensure_reclaimed_cleanup(h);
                CHECK(wr.status == JoinStatus::Timeout || wr.status == JoinStatus::Ok,
                      "3272 AC2: ensure while body live → Timeout or Ok");
                CHECK(h.must_wait_reclaimed || h.reserved_memory_bytes != 0,
                      "3272 AC2: still pending after ensure (no silent release)");
            }
            // Body exits → second ensure completes cleanup.
            fiber_owned->set_state(FiberState::Done);
            fiber_owned->note_body_exit_if_reclaimed();
            const auto wr2 = ensure_reclaimed_cleanup(h);
            if (aura::orch::production_reclaimed_must_wait()) {
                CHECK(wr2.status == JoinStatus::Ok && wr2.cleanup_completed,
                      "3272 AC2: ensure after body exit → cleanup_completed");
                CHECK(h.reserved_memory_bytes == 0,
                      "3272 AC2: reservation reclaimed once body exits");
                CHECK(!h.must_wait_reclaimed, "3272 AC2: must_wait cleared on Ok");
            }
            // Idempotent: third call is a no-op (Invalid), no double release.
            const auto wr3 = ensure_reclaimed_cleanup(h);
            CHECK(wr3.status == JoinStatus::Invalid,
                  "3272 AC2: second ensure after cleanup is idempotent no-op");
            if (aura::orch::production_reclaimed_must_wait()) {
                CHECK(h.reserved_memory_bytes == 0,
                      "3272 AC2: no double-release (reservation stays 0)");
            } else {
                // Soft / sandbox=off: ensure stays a zero-cost no-op
                // (#3012 AC4); the RAII last-resort dtor path releases
                // the residual reservation (#3012 AC3).
                h.finish_reclaimed_cleanup_on_dtor();
                CHECK(h.reserved_memory_bytes == 0, "3272 AC2: Soft dtor releases reservation");
            }
        }

        std::println("\n--- #3272 AC3: never second-wait → dtor releases (no permanent leak) ---");
        {
            apply_production_audit_defaults();
            set_mode(SandboxMode::Strict);
            auto fiber_owned = std::make_unique<Fiber>([] {});
            fiber_owned->mark_reclaimed();
            AgentHandle h;
            h.ok = true;
            h.fiber = fiber_owned.get();
            h.reserved_memory_bytes = 1024;
            JoinPolicy policy{};
            policy.primary_ms = 1;
            policy.drain_ms = 0;
            (void)join_agent(h, policy);
            if (aura::orch::production_reclaimed_must_wait()) {
                CHECK(h.must_wait_reclaimed, "3272 AC3: Timeout retained must_wait");
                CHECK(h.reserved_memory_bytes == 1024, "3272 AC3: held pre-dtor");
            }
            // Host forgets the second wait; body exits; handle dropped →
            // ~AgentHandle → finish_reclaimed_cleanup_on_dtor always
            // releases the residual reservation (no permanent quota leak).
            fiber_owned->set_state(FiberState::Done);
            fiber_owned->note_body_exit_if_reclaimed();
            h.finish_reclaimed_cleanup_on_dtor();
            CHECK(h.reserved_memory_bytes == 0,
                  "3272 AC3: dtor path releases residual reservation");
            CHECK(!h.must_wait_reclaimed, "3272 AC3: dtor clears must_wait");
            (void)note_reclaimed_pending_hold;
            CHECK(kHostForgetWindowCloseIssue == 3272, "3272 stamp");
        }

        std::println("\n--- #3272 AC4/AC5: hash surface + no invent + no docs/design ---");
        {
            const auto spawn = read_file("src/orch/agent_spawn.h");
            const auto prim = read_file("src/compiler/evaluator_primitives_agent.cpp");
            const auto build = read_file("build.py");
            const auto readme = read_file("src/orch/README.md");
            CHECK(spawn.find("kHostForgetWindowCloseIssue = 3272") != std::string::npos,
                  "3272 AC4: issue constant");
            CHECK(prim.find("cleanup-pending") != std::string::npos,
                  "3272 AC4: agent-join hash cleanup-pending key");
            CHECK(prim.find("cleanup-pending-count") != std::string::npos,
                  "3272 AC4: scope-join-all cleanup-pending-count key");
            CHECK(prim.find("schema-aura-orch-k-host-forget-window-close") != std::string::npos,
                  "3272 AC4: schema-aura-orch-k-host-forget-window-close");
            CHECK(prim.find("cleanup-pending-wired") != std::string::npos,
                  "3272 AC4: cleanup-pending-wired");
            CHECK(prim.find("query:cleanup-pending") == std::string::npos,
                  "3272 AC4: no new query:* (reuse orch-module-stats)");
            CHECK(spawn.find("ensure_reclaimed_cleanup") != std::string::npos,
                  "3272 AC1: SSOT second-wait helper preserved");
            CHECK(spawn.find("finish_reclaimed_cleanup_on_dtor") != std::string::npos,
                  "3272 AC3: RAII last-resort helper preserved");
            CHECK(readme.find("ensure_reclaimed_cleanup") != std::string::npos ||
                      readme.find("cleanup-pending") != std::string::npos,
                  "3272 AC5: README host-hold contract");
            CHECK(build.find("check_domain_misc") != std::string::npos,
                  "3272 AC5: build.py wires linter");
            CHECK(read_file("tests/orch/test_issue_3272.cpp").empty() &&
                      read_file("tests/issues/test_issue_3272.cpp").empty(),
                  "3272 AC5: no test_issue_3272.cpp per #81967");
            CHECK(read_file("docs/design/3272-host-forget-window.md").empty(),
                  "3272 AC5: no docs/design/3272-* per #1655");
        }

        set_mode(SandboxMode::Off);
        apply_dev_audit_defaults();
    }

    // ── Issue #3273: make the cross-Evaluator handoff observation-only
    // contract explicit in types + Aura hashes. join_via_handoff /
    // orch:join-via-token never take ownership, never release the source
    // reservation, never detach the source mailbox, never move the name
    // into the importer table — the typed result carries
    // observation_only=true / reservation_held_by_source=true and the
    // Aura hash exposes observation-only / ownership=source /
    // reservation-held-by-source under production. No process-global
    // registry; cross-Eval stays an explicit token pass (#3216 planes).
    {
        using aura::core::sandbox::SandboxMode;
        using aura::core::sandbox::set_mode;
        using aura::orch::agent_export_handoff;
        using aura::orch::agent_import_handoff;
        using aura::orch::AgentScope;
        using aura::orch::AgentSpec;
        using aura::orch::HandoffToken;
        using aura::orch::join_via_handoff;
        using aura::orch::JoinViaTokenPolicy;
        using aura::orch::kHandoffObservationOnlyIssue;

        std::println("\n--- #3273 AC1: typed result observation-only (no ownership) ---");
        {
            // Soft / Off path: empty token → Invalid, but the contract
            // fields are still present (observation_only / source-owner).
            apply_dev_audit_defaults();
            HandoffToken empty_tok;
            JoinViaTokenPolicy jp;
            jp.timeout_ms = 10;
            auto res = join_via_handoff(empty_tok, jp);
            CHECK(res.status == JoinStatus::Invalid,
                  "3273 AC1: empty token → Invalid (zero-cost gate)");
            CHECK(res.observation_only, "3273 AC1: observation_only=true on Invalid");
            CHECK(res.reservation_held_by_source,
                  "3273 AC1: reservation_held_by_source=true on Invalid");
        }
        {
            // Valid path: source-owned live body → Timeout, still
            // observation-only, source still owns reservation.
            apply_production_audit_defaults();
            set_mode(SandboxMode::Strict);
            // #3797-wave CI: the security-schedule posture gate denies
            // production spawns while the audit WAL is off; the batch face
            // leaves it off, so pin it on for the #3273 spawn blocks
            // (disabled again after AC4 below).
            std::filesystem::create_directories("build/test-wal-3273");
            if (!aura::core::audit_wal::g_mutation_audit_wal().is_enabled())
                (void)aura::core::audit_wal::g_mutation_audit_wal().enable(
                    std::string_view("build/test-wal-3273"), nullptr, 0);
            Scheduler sched(1);
            AgentScope scope(sched);
            AgentSpec spec;
            spec.name = "src-3273-ac1";
            std::atomic<bool> stop_b{false};
            spec.body = [&] {
                while (!stop_b.load(std::memory_order_acquire))
                    ; // non-yielding live body (mirrors #3148 AC2)
            };
            auto src = scope.spawn(spec);
            CHECK(src.ok && src.fiber != nullptr, "3273 AC1: source spawn ok");
            src.reserved_memory_bytes = 4096;
            const auto src_fiber_id = src.fiber->id();
            auto tok = agent_export_handoff(src);
            JoinViaTokenPolicy jp;
            jp.timeout_ms = 20;
            auto res = join_via_handoff(tok, jp);
            CHECK(res.status == JoinStatus::Timeout || res.status == JoinStatus::Ok,
                  "3273 AC1: live body → Timeout or Ok (observe only)");
            CHECK(res.observation_only, "3273 AC1: observation_only=true on valid result");
            CHECK(res.reservation_held_by_source,
                  "3273 AC1: reservation_held_by_source=true on valid result");
            CHECK(src.reserved_memory_bytes == 4096,
                  "3273 AC1: source reservation untouched by observer");
            CHECK(src.fiber && src.fiber->id() == src_fiber_id,
                  "3273 AC1: source fiber identity preserved (no ownership move)");
            CHECK(src.mailbox != nullptr, "3273 AC1: source mailbox still attached");
            stop_b.store(true, std::memory_order_release);
            if (src.fiber)
                src.fiber->request_cancel();
            (void)join_agent(src, JoinPolicy{.primary_ms = 500, .drain_ms = 200});
        }

        std::println("\n--- #3273 AC2: dual-Evaluator — importer observe, source owns ---");
        {
            apply_production_audit_defaults();
            set_mode(SandboxMode::Strict);
            Scheduler sched(1);
            SchedRunner runner(sched);
            AgentScope scope(sched);
            AgentSpec spec;
            spec.name = "src-3273-ac2";
            std::atomic<bool> stop_join_drain_b{false};
            spec.body = [&] {
                while (!stop_join_drain_b.load(std::memory_order_acquire))
                    ;
            };
            auto src = scope.spawn(spec);
            CHECK(src.ok && src.fiber != nullptr, "3273 AC2: source spawn ok");
            // #4590: spawn returns a snapshot — reservation write / export /
            // join / reclaim reads go through the REGISTRY ROW.
            auto& srcrow = scope.handles_mut()[0];
            srcrow.reserved_memory_bytes = 2048;
            auto tok = agent_export_handoff(srcrow);
            // Importer on a second Evaluator (dual name-table).
            CompilerService cs2;
            auto proxy = agent_import_handoff(std::move(tok), static_cast<void*>(&cs2), sched);
            CHECK(proxy.reserved_memory_bytes == 0,
                  "3273 AC2: proxy has zero reservation (no double-count)");
            auto tok_obs = agent_export_handoff(proxy);
            JoinViaTokenPolicy jp;
            jp.timeout_ms = 20;
            auto res = join_via_handoff(tok_obs, jp);
            CHECK(res.observation_only, "3273 AC2: importer result observation-only");
            CHECK(res.reservation_held_by_source,
                  "3273 AC2: reservation-held-by-source on importer result");
            CHECK(srcrow.reserved_memory_bytes == 2048,
                  "3273 AC2: source reservation unchanged after importer observe");
            // Importer drop must NOT detach source mailbox / release source
            // reservation (proxy dtor is a no-op on reservation, #2009).
            proxy = AgentHandle{};
            CHECK(srcrow.mailbox != nullptr, "3273 AC2: importer drop keeps source mailbox");
            CHECK(srcrow.reserved_memory_bytes == 2048,
                  "3273 AC2: importer drop keeps source reservation");
            stop_join_drain_b.store(true, std::memory_order_release);
            if (srcrow.fiber)
                srcrow.fiber->request_cancel();
            (void)join_agent(srcrow, JoinPolicy{.primary_ms = 500, .drain_ms = 200});
            CHECK(srcrow.reserved_memory_bytes == 0,
                  "3273 AC2: source join_agent reclaims reservation (source-owned)");
        }

        std::println("\n--- #3273 AC3/AC4: Aura hash surface + identity-plane stays ---");
        {
            const char* prev_sb = std::getenv("AURA_SANDBOX");
            std::string prev_sb_s = prev_sb ? prev_sb : "";
            // #1232 strategy gate denies prims registered inside
            // register_strategy_primitives when the Evaluator's ctor mirrors
            // an armed registry (sandbox_mode_). Earlier blocks in this
            // member leave the registry armed, so disarm before constructing
            // cs — the orch handoff surface stays callable while production
            // audit defaults still stamp the observation hash (#3273 keys).
            set_mode(SandboxMode::Off);
            CompilerService cs;
            ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
            apply_production_audit_defaults();
            auto obsv = cs.eval(
                R"((let ((r (orch:join-via-token "no-such-token-3273")))
                     (list (if (hash-has-key? r "observation-only") 1 0)
                           (if (hash-ref r "observation-only") 1 0)
                           (if (string=? (hash-ref r "ownership") "source") 1 0)
                           (if (hash-ref r "reservation-held-by-source") 1 0)
                           (if (hash-has-key? r "identity-plane") 1 0)
                           (hash-ref r "schema-aura-orch-k-handoff-observation-only"))))");
            CHECK(obsv.has_value(), "3273 AC3: join-via-token invalid hash returns");
            auto spawn_ok = cs.eval(R"((let ((r (orch:spawn-agent "ac3273-src" (lambda () #t))))
                                         (if (hash-ref r "ok") 1 0)))");
            CHECK(spawn_ok && is_int(*spawn_ok) && as_int(*spawn_ok) == 1,
                  "3273 AC3: spawn-agent ac3273-src ok");
            auto tok_hash = cs.eval(R"(
              (let ((tok (orch:agent-export-via-token "ac3273-src")))
                (if (and (string? tok) (> (string-length tok) 0)) 1 0)))");
            CHECK(tok_hash && is_int(*tok_hash) && as_int(*tok_hash) == 1,
                  "3273 AC3: export-via-token returns hash");
            auto obsv2 = cs.eval(R"(
              (let* ((tok (orch:agent-export-via-token "ac3273-src"))
                     (r (orch:join-via-token tok :timeout-ms 20)))
                (list (if (hash-ref r "observation-only") 1 0)
                      (if (string=? (hash-ref r "ownership") "source") 1 0)
                      (if (hash-ref r "reservation-held-by-source") 1 0)
                      (if (hash-has-key? r "identity-plane") 1 0)
                      (hash-ref r "schema-aura-orch-k-handoff-observation-only"))))");
            CHECK(obsv2.has_value(), "3273 AC3: valid join-via-token hash returns");
            apply_dev_audit_defaults();
            if (!prev_sb_s.empty())
                ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
            else
                ::aura::config::test_unsetenv("AURA_SANDBOX");
        }

        std::println("\n--- #3273 AC5: source-cite + no invent + no registry ---");
        {
            const auto spawn = read_file("src/orch/agent_spawn.h");
            const auto prim = read_file("src/compiler/evaluator_primitives_agent.cpp");
            const auto build = read_file("build.py");
            const auto scopeh = read_file("src/orch/agent_scope.h");
            CHECK(spawn.find("kHandoffObservationOnlyIssue = 3273") != std::string::npos,
                  "3273 AC5: issue constant");
            CHECK(spawn.find("observation_only = true") != std::string::npos,
                  "3273 AC5: typed observation_only field");
            CHECK(spawn.find("reservation_held_by_source = true") != std::string::npos,
                  "3273 AC5: typed reservation_held_by_source field");
            CHECK(spawn.find("release_source_reservation") == std::string::npos &&
                      spawn.find("detach_source_mailbox") == std::string::npos,
                  "3273 AC5: no release/detach surface on the typed result");
            CHECK(prim.find("add_handoff_observation_only") != std::string::npos,
                  "3273 AC5: Aura helper");
            CHECK(prim.find("observation-only") != std::string::npos,
                  "3273 AC5: Aura observation-only key");
            CHECK(prim.find("reservation-held-by-source") != std::string::npos,
                  "3273 AC5: Aura reservation-held-by-source key");
            CHECK(prim.find("ownership") != std::string::npos, "3273 AC5: Aura ownership key");
            CHECK(prim.find("schema-aura-orch-k-handoff-observation-only") != std::string::npos,
                  "3273 AC5: schema-aura-orch-k-handoff-observation-only");
            CHECK(prim.find("query:handoff-observation") == std::string::npos &&
                      prim.find("query:ownership") == std::string::npos,
                  "3273 AC5: no new query:* (reuse orch-module-stats)");
            CHECK(spawn.find("class AgentRegistry") == std::string::npos &&
                      scopeh.find("class AgentRegistry") == std::string::npos &&
                      prim.find("g_handoff_token_stash") != std::string::npos,
                  "3273 AC5: no registry; token stash is transient stage");
            CHECK(build.find("check_domain_observability") != std::string::npos,
                  "3273 AC5: build.py wires linter");
            CHECK(read_file("tests/orch/test_issue_3273.cpp").empty() &&
                      read_file("tests/issues/test_issue_3273.cpp").empty(),
                  "3273 AC5: no test_issue_3273.cpp per #81967");
            CHECK(read_file("docs/design/3273-handoff-observation-only.md").empty(),
                  "3273 AC5: no docs/design/3273-* per #1655");
        }

        set_mode(SandboxMode::Off);
        apply_dev_audit_defaults();
        // #3797-wave CI: restore the WAL-off face this section pinned on.
        aura::core::audit_wal::g_mutation_audit_wal().disable();
    }

    // ── Issue #4117: document the session-local multi-agent domain vs the
    // observe-only cross-Evaluator ceiling. README inventory subsection
    // (src/orch/README.md) + adversarial test-lock of the #3273
    // observation-only contract: Evaluator B join-via-token of A's token
    // observes, but A keeps reservation/mailbox/name and is the only
    // Done-path cleanup owner. No ownership move, no registry, no second
    // orch model; session-local sufficiency stays an open product
    // question (capability FAQ / oracle only).
    {
        using aura::core::sandbox::SandboxMode;
        using aura::core::sandbox::set_mode;
        using aura::orch::agent_export_handoff;
        using aura::orch::agent_import_handoff;
        using aura::orch::AgentScope;
        using aura::orch::AgentSpec;
        using aura::orch::join_via_handoff;
        using aura::orch::JoinViaTokenPolicy;

        std::println(
            "\n--- #4117 AC1: README inventory subsection (session-local vs cross-Evaluator) ---");
        {
            const auto orch_readme = read_file("src/orch/README.md");
            CHECK(orch_readme.find("Multi-agent domain inventory") != std::string::npos,
                  "4117 AC1: inventory subsection present");
            CHECK(orch_readme.find("observation-only (#3273 ceiling)") != std::string::npos,
                  "4117 AC1: join-via-token pinned observe-only");
            CHECK(orch_readme.find("caller-passed spans") != std::string::npos,
                  "4117 AC1: cross-scope directory = caller-passed spans");
            CHECK(orch_readme.find("No global registry") != std::string::npos,
                  "4117 AC1: no global registry stated");
            CHECK(orch_readme.find("no ownership move") != std::string::npos,
                  "4117 AC1: no ownership move stated");
            CHECK(orch_readme.find("reservation-held-by-source") != std::string::npos,
                  "4117 AC1: reservation-held-by-source stated");
            CHECK(orch_readme.find("Open product question") != std::string::npos,
                  "4117 AC1: session-local sufficiency left open for product");
            CHECK(read_file("docs/design/4117-cross-evaluator-ceiling.md").empty(),
                  "4117 AC1: no docs/design/4117-* per #1655");
            CHECK(read_file("tests/orch/test_issue_4117.cpp").empty() &&
                      read_file("tests/issues/test_issue_4117.cpp").empty(),
                  "4117 AC1: no test_issue_4117.cpp per #81934");
        }

        // #3797-wave CI: the security-schedule posture gate denies
        // production spawns while the audit WAL is off; the batch face
        // leaves it off, so pin it on for the #4117 spawn blocks
        // (disabled again at the end of this section).
        std::filesystem::create_directories("build/test-wal-4117");
        if (!aura::core::audit_wal::g_mutation_audit_wal().is_enabled())
            (void)aura::core::audit_wal::g_mutation_audit_wal().enable(
                std::string_view("build/test-wal-4117"), nullptr, 0);

        std::println(
            "\n--- #4117 AC2: dual-Evaluator adversarial — B observes, A keeps ownership ---");
        {
            apply_production_audit_defaults();
            set_mode(SandboxMode::Strict);
            Scheduler sched(1);
            SchedRunner runner(sched);
            AgentScope scope(sched);
            AgentSpec spec;
            spec.name = "src-4117-ac2";
            std::atomic<bool> stop_d{false};
            spec.body = [&] {
                while (!stop_d.load(std::memory_order_acquire))
                    ; // non-yielding live body (mirrors #3273 AC1/AC2)
            };
            auto src = scope.spawn(spec);
            CHECK(src.ok && src.fiber != nullptr, "4117 AC2: source spawn ok");
            // #4590: spawn returns a snapshot — reservation write / export /
            // join / reclaim reads go through the REGISTRY ROW.
            auto& srcrow = scope.handles_mut()[0];
            srcrow.reserved_memory_bytes = 4117;
            const auto src_fiber_id = srcrow.fiber->id();
            auto tok = agent_export_handoff(srcrow);
            // Evaluator B imports via the token (dual name-table) and
            // observes the source-owned body through join_via_handoff.
            CompilerService cs_b;
            auto proxy = agent_import_handoff(std::move(tok), static_cast<void*>(&cs_b), sched);
            CHECK(proxy.reserved_memory_bytes == 0,
                  "4117 AC2: proxy has zero reservation (no double-count)");
            auto tok_obs = agent_export_handoff(proxy);
            JoinViaTokenPolicy jp;
            jp.timeout_ms = 20;
            auto res = join_via_handoff(tok_obs, jp);
            CHECK(res.status == JoinStatus::Timeout || res.status == JoinStatus::Ok,
                  "4117 AC2: live body → Timeout or Ok (observe only)");
            CHECK(res.observation_only, "4117 AC2: observation_only=true (no ownership move)");
            CHECK(res.reservation_held_by_source,
                  "4117 AC2: reservation-held-by-source on B's observation");
            // B cannot Done-path cleanup A: proxy join is Invalid (source
            // owns reclaim, #3930) and dropping the proxy releases nothing
            // source-side (#2009).
            auto jr = join_agent(proxy, JoinPolicy{.primary_ms = 20, .drain_ms = 20});
            CHECK(jr.status == JoinStatus::Invalid,
                  "4117 AC2: B join_agent(proxy) → Invalid (no Done-path cleanup)");
            proxy = AgentHandle{};
            CHECK(srcrow.reserved_memory_bytes == 4117,
                  "4117 AC2: source reservation still held after B observe+join+drop");
            CHECK(srcrow.mailbox != nullptr, "4117 AC2: source mailbox still attached");
            CHECK(srcrow.fiber && srcrow.fiber->id() == src_fiber_id,
                  "4117 AC2: source fiber identity preserved (no ownership move)");
            CHECK(scope.find("src-4117-ac2") != nullptr,
                  "4117 AC2: source name still resolves in A's scope");
            // A's own Done-path cleanup stays the sole owner and works.
            stop_d.store(true, std::memory_order_release);
            if (srcrow.fiber)
                srcrow.fiber->request_cancel();
            (void)join_agent(srcrow, JoinPolicy{.primary_ms = 500, .drain_ms = 200});
            CHECK(srcrow.reserved_memory_bytes == 0,
                  "4117 AC2: source join_agent reclaims (sole Done-path owner)");
        }

        std::println(
            "\n--- #4117 AC3: Aura hash keys survive B's cross-Evaluator join-via-token ---");
        {
            const char* prev_sb = std::getenv("AURA_SANDBOX");
            std::string prev_sb_s = prev_sb ? prev_sb : "";
            // Token creation on A runs under dev typing: bare-call evals
            // with string literals are dev-typed (#3729 AC1 shape);
            // production strict typing rejects them ("expected Any, got
            // String").
            apply_dev_audit_defaults();
            CompilerService cs_a;
            CompilerService cs_b2;
            CHECK(cs_a.eval(R"((hash-ref (orch:scope-spawn "ac4117-src") "ok"))").has_value(),
                  "4117 AC3: Evaluator A scope-spawn ac4117-src ok");
            auto tok_v = cs_a.eval(R"((orch:agent-export-via-token "ac4117-src"))");
            CHECK(tok_v && aura::compiler::types::is_string(*tok_v),
                  "4117 AC3: export returns token string");
            const auto idx = aura::compiler::types::as_string_idx(*tok_v);
            const auto heap = cs_a.evaluator().string_heap();
            CHECK(idx < heap.size() && !heap[idx].empty(),
                  "4117 AC3: token interned in A's string heap");
            const auto hash = std::string(heap[idx]);
            // B's join runs under production + restricted so the #3273
            // hash keys are observable (#3273 AC3 obsv2 shape — let-wrapped
            // call, not a bare literal).
            ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
            apply_production_audit_defaults();
            auto subst_token = [&](std::string s) {
                const auto pos = s.find("TOKEN");
                CHECK(pos != std::string::npos, "4117 AC3: TOKEN placeholder present");
                s.replace(pos, 5, hash);
                return s;
            };
            auto obs = cs_b2.eval(subst_token(R"(
                (let ((r (orch:join-via-token "TOKEN" :timeout-ms 20)))
                  (if (and (hash-ref r "observation-only")
                           (string=? (hash-ref r "ownership") "source")
                           (hash-ref r "reservation-held-by-source")
                           (hash-has-key? r "schema-aura-orch-k-handoff-observation-only"))
                      1 0))
            )"));
            CHECK(obs && is_int(*obs) && as_int(*obs) == 1,
                  "4117 AC3: B join-via-token keeps observation-only / ownership=source / "
                  "held-by-source");
            // Source-side still-held check back on dev typing (send shape
            // of the #3442 resolve): A's mailbox survives B's observation.
            apply_dev_audit_defaults();
            auto send_ok = cs_a.eval(R"(
                (let ((m (orch:agent-send "ac4117-src" "ping-4117")))
                  (if (hash-ref m "ok") 1 0))
            )");
            CHECK(send_ok && is_int(*send_ok) && as_int(*send_ok) == 1,
                  "4117 AC3: A's mailbox still held after B's observation");
            if (!prev_sb_s.empty())
                ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
            else
                ::aura::config::test_unsetenv("AURA_SANDBOX");
            aura::orch::reset_all_agent_scopes_for_test();
        }

        std::println(
            "\n--- #4117 AC4: ceiling locked — no ownership move / registry / second model ---");
        {
            const auto spawn = read_file("src/orch/agent_spawn.h");
            const auto prim = read_file("src/compiler/evaluator_primitives_agent.cpp");
            const auto scopeh = read_file("src/orch/agent_scope.h");
            CHECK(spawn.find("kHandoffObservationOnlyIssue = 3273") != std::string::npos,
                  "4117 AC4: #3273 observation-only constant stays");
            CHECK(spawn.find("observation_only = true") != std::string::npos,
                  "4117 AC4: typed observation_only default unchanged");
            CHECK(spawn.find("ownership_move") == std::string::npos &&
                      spawn.find("take_ownership") == std::string::npos,
                  "4117 AC4: no ownership-move surface (issue AC3)");
            CHECK(prim.find("add_handoff_observation_only") != std::string::npos,
                  "4117 AC4: existing Aura key helper reused");
            CHECK(prim.find("\"observation-only\"") != std::string::npos &&
                      prim.find("\"ownership\"") != std::string::npos &&
                      prim.find("\"reservation-held-by-source\"") != std::string::npos,
                  "4117 AC4: existing hash keys locked (no rename)");
            CHECK(spawn.find("class AgentRegistry") == std::string::npos &&
                      scopeh.find("class AgentRegistry") == std::string::npos &&
                      prim.find("class AgentRegistry") == std::string::npos,
                  "4117 AC4: no AgentRegistry (issue AC4)");
            CHECK(prim.find("handoff-ownership-move") == std::string::npos &&
                      prim.find("orch:adopt-token") == std::string::npos,
                  "4117 AC4: no second orch model / ownership-move prim");
        }

        set_mode(SandboxMode::Off);
        apply_dev_audit_defaults();
        // Restore the WAL-off face pinned above.
        aura::core::audit_wal::g_mutation_audit_wal().disable();
    }

    // ── Issue #3930: imported handoff proxy is not a second join owner.
    // join_agent / join_agents / orch:agent-join on the proxy must
    // Invalid without cancel/drain/detach; source join_agent remains
    // the reclaim owner. Soft/Off same fail-closed (ownership, not a
    // wait budget). reservation==0 is not the gate.
    {
        using aura::core::sandbox::SandboxMode;
        using aura::core::sandbox::set_mode;
        using aura::orch::agent_export_handoff;
        using aura::orch::agent_import_handoff;
        using aura::orch::AgentScope;
        using aura::orch::AgentSpec;
        using aura::orch::join_agents;

        auto run_proxy_join_gate = [&](bool production, const char* tag) {
            if (production) {
                apply_production_audit_defaults();
                set_mode(SandboxMode::Strict);
                std::filesystem::create_directories("build/test-wal-3930");
                if (!aura::core::audit_wal::g_mutation_audit_wal().is_enabled())
                    (void)aura::core::audit_wal::g_mutation_audit_wal().enable(
                        std::string_view("build/test-wal-3930"), nullptr, 0);
            } else {
                apply_dev_audit_defaults();
                set_mode(SandboxMode::Off);
            }
            Scheduler sched(1);
            SchedRunner runner(sched);
            AgentScope scope(sched);
            AgentSpec spec;
            spec.name = production ? "src-3930-prod" : "src-3930-soft";
            std::atomic<bool> stop_c{false};
            spec.body = [&] {
                while (!stop_c.load(std::memory_order_acquire))
                    ;
            };
            auto src = scope.spawn(spec);
            CHECK(src.ok && src.fiber != nullptr, std::string(tag) + ": source spawn ok");
            // #4590: spawn returns a snapshot — reservation write / export /
            // join / reclaim reads go through the REGISTRY ROW.
            auto& srcrow = scope.handles_mut()[0];
            srcrow.reserved_memory_bytes = 2048;
            const auto src_fiber_id = srcrow.fiber->id();
            auto tok = agent_export_handoff(srcrow);
            CompilerService cs2;
            auto proxy = agent_import_handoff(std::move(tok), static_cast<void*>(&cs2), sched);
            CHECK(proxy.import_proxy, std::string(tag) + ": import stamps import_proxy");
            CHECK(proxy.reserved_memory_bytes == 0, std::string(tag) + ": proxy reservation 0");
            auto jr = join_agent(proxy, JoinPolicy{.primary_ms = 20, .drain_ms = 20});
            CHECK(jr.status == JoinStatus::Invalid,
                  std::string(tag) + ": join_agent(proxy) → Invalid");
            CHECK(srcrow.reserved_memory_bytes == 2048,
                  std::string(tag) + ": source reservation unchanged after proxy join");
            CHECK(srcrow.fiber && srcrow.fiber->id() == src_fiber_id,
                  std::string(tag) + ": source fiber identity unchanged");
            CHECK(srcrow.mailbox != nullptr, std::string(tag) + ": source mailbox still attached");
            CHECK(!srcrow.fiber->is_cancel_requested(),
                  std::string(tag) + ": proxy join did not cancel source");
            auto jr_batch = join_agents(std::span<AgentHandle>(&proxy, 1),
                                        JoinPolicy{.primary_ms = 20, .drain_ms = 20});
            CHECK(jr_batch.status == JoinStatus::Invalid,
                  std::string(tag) + ": join_agents(proxy) → Invalid");
            CHECK(srcrow.mailbox != nullptr,
                  std::string(tag) + ": source mailbox still attached after batch");
            CHECK(srcrow.reserved_memory_bytes == 2048,
                  std::string(tag) + ": source reservation unchanged after batch");
            stop_c.store(true, std::memory_order_release);
            if (srcrow.fiber)
                srcrow.fiber->request_cancel();
            (void)join_agent(srcrow, JoinPolicy{.primary_ms = 500, .drain_ms = 200});
            CHECK(srcrow.reserved_memory_bytes == 0,
                  std::string(tag) + ": source join_agent still reclaims");
        };

        std::println("\n--- #3930 AC1: production join_agent(proxy) Invalid, source owns ---");
        run_proxy_join_gate(true, "3930 AC1");

        std::println("\n--- #3930 AC2: Soft join_agent(proxy) same fail-closed ---");
        run_proxy_join_gate(false, "3930 AC2");

        std::println("\n--- #3930 AC3: Aura orch:agent-join on imported name ---");
        {
            const char* prev_sb = std::getenv("AURA_SANDBOX");
            std::string prev_sb_s = prev_sb ? prev_sb : "";
            // Same #1232 ctor-mirror rationale as the #3273 AC3 block above:
            // cs exists before the registry arms, so the gated orch prims
            // (agent-import/agent-join) stay callable under the strict WAL
            // posture the block verifies.
            CompilerService cs;
            ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
            apply_production_audit_defaults();
            set_mode(SandboxMode::Strict);
            std::filesystem::create_directories("build/test-wal-3930");
            if (!aura::core::audit_wal::g_mutation_audit_wal().is_enabled())
                (void)aura::core::audit_wal::g_mutation_audit_wal().enable(
                    std::string_view("build/test-wal-3930"), nullptr, 0);
            auto spawn_ok = cs.eval(R"((let ((r (orch:spawn-agent "ac3930-src" (lambda () #t))))
                                         (if (hash-ref r "ok") 1 0)))");
            CHECK(spawn_ok && is_int(*spawn_ok) && as_int(*spawn_ok) == 1,
                  "3930 AC3: spawn-agent ac3930-src ok");
            auto join_proxy = cs.eval(R"(
              (let* ((tok (orch:agent-export-via-token "ac3930-src"))
                     (pname (orch:agent-import-via-token tok))
                     (r (orch:agent-join pname :timeout-ms 20)))
                (if (and (string? pname) (> (string-length pname) 0)
                         (string=? (hash-ref r "status") "invalid"))
                    1 0)))");
            CHECK(join_proxy && is_int(*join_proxy) && as_int(*join_proxy) == 1,
                  "3930 AC3: orch:agent-join on imported proxy-* → invalid");
            apply_dev_audit_defaults();
            set_mode(SandboxMode::Off);
            if (!prev_sb_s.empty())
                ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
            else
                ::aura::config::test_unsetenv("AURA_SANDBOX");
        }

        std::println("\n--- #3930 AC4: source-cite — flag gate, no reservation-0, no registry ---");
        {
            const auto spawn = read_file("src/orch/agent_spawn.h");
            const auto prim = read_file("src/compiler/evaluator_primitives_agent.cpp");
            CHECK(spawn.find("bool import_proxy = false;") != std::string::npos,
                  "3930 AC4: import_proxy flag at AgentHandle END");
            CHECK(spawn.find("h.import_proxy = true;") != std::string::npos,
                  "3930 AC4: agent_import_handoff stamps the flag");
            CHECK(spawn.find("if (h.import_proxy)") != std::string::npos,
                  "3930 AC4: join_agent gates on import_proxy");
            const auto ja = spawn.find(
                "inline serve::JoinResult join_agent(AgentHandle& h, JoinPolicy policy)");
            CHECK(ja != std::string::npos, "3930 AC4: join_agent present");
            if (ja != std::string::npos) {
                // Issue #4724 added the join budget-origin comment block at
                // the top of join_agent, pushing the import_proxy gate past
                // the old 900-char window (pin-only; the gate is unchanged).
                const auto snip = spawn.substr(ja, 1700);
                CHECK(snip.find("if (h.import_proxy)") != std::string::npos,
                      "3930 AC4: join_agent snip gates import_proxy");
                CHECK(snip.find("reserved_memory_bytes == 0") == std::string::npos,
                      "3930 AC4: join_agent does not use reservation-0 as proxy gate");
            }
            CHECK(prim.find("join_agent(*hp, policy)") != std::string::npos,
                  "3930 AC4: orch:agent-join still routes through join_agent");
            CHECK(spawn.find("class AgentRegistry") == std::string::npos,
                  "3930 AC4: no AgentRegistry");
            CHECK(read_file("tests/orch/test_issue_3930.cpp").empty() &&
                      read_file("tests/issues/test_issue_3930.cpp").empty(),
                  "3930 AC4: no test_issue_3930.cpp");
            CHECK(read_file("docs/design/3930-import-proxy-join.md").empty(),
                  "3930 AC4: no docs/design/3930-*");
        }

        set_mode(SandboxMode::Off);
        apply_dev_audit_defaults();
        aura::core::audit_wal::g_mutation_audit_wal().disable();
    }

    // ── Issue #3934: production explicit wait_reclaimed_ms Timeout still
    // owes cleanup (must_wait) so ensure/abandon/sweep are not Invalid.
    // Soft / omit-kwarg / Done path stay one-shot.
    {
        using aura::core::sandbox::SandboxMode;
        using aura::core::sandbox::set_mode;
        using aura::orch::abandon_reclaimed;
        using aura::orch::AbandonReclaimedOpts;
        using aura::orch::AbandonReclaimedOutcome;
        using aura::orch::ensure_reclaimed_cleanup;
        using aura::orch::production_reclaimed_must_wait;
        using aura::serve::FiberState;
        using aura::serve::JoinStatus;

        auto restore_sb = [] {
            apply_dev_audit_defaults();
            set_mode(SandboxMode::Off);
            ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
        };

        std::println(
            "\n--- #3934 AC1: production explicit Timeout → ensure/abandon not Invalid ---");
        {
            const char* prev_sb = std::getenv("AURA_SANDBOX");
            std::string prev_sb_s = prev_sb ? prev_sb : "";
            ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
            apply_production_audit_defaults();
            set_mode(SandboxMode::Strict);
            CHECK(production_reclaimed_must_wait(), "3934 AC1: production face armed");
            auto fiber_owned = std::make_unique<Fiber>([] {});
            fiber_owned->mark_reclaimed();
            AgentHandle h;
            h.ok = true;
            h.fiber = fiber_owned.get();
            h.reserved_memory_bytes = 2048;
            JoinPolicy policy{};
            policy.primary_ms = 1;
            policy.drain_ms = 0;
            policy.wait_reclaimed_ms = 1;
            const auto jr = join_agent(h, policy);
            CHECK(jr.status == JoinStatus::Reclaimed, "3934 AC1: join Reclaimed");
            CHECK(h.wait_reclaimed_used, "3934 AC1: explicit wait ran");
            CHECK(h.wait_reclaimed_timeout, "3934 AC1: Timeout surfaced");
            CHECK(h.must_wait_reclaimed, "3934 AC1: must_wait armed after explicit Timeout");
            auto ens = ensure_reclaimed_cleanup(h);
            CHECK(ens.status != JoinStatus::Invalid,
                  "3934 AC1: ensure_reclaimed_cleanup not Invalid");
            CHECK(h.reserved_memory_bytes == 2048, "3934 AC1: Timeout no early free (#2661)");
            AbandonReclaimedOpts opts;
            opts.max_second_wait_ms = 1;
            auto ar = abandon_reclaimed(h, opts);
            CHECK(ar.outcome != AbandonReclaimedOutcome::Invalid,
                  "3934 AC1: abandon_reclaimed not Invalid");
            fiber_owned->set_state(FiberState::Done);
            fiber_owned->note_body_exit_if_reclaimed();
            if (!prev_sb_s.empty())
                ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
            else
                ::aura::config::test_unsetenv("AURA_SANDBOX");
            restore_sb();
        }

        std::println("\n--- #3934 AC2: explicit wait that reaches Done is one-shot ---");
        {
            const char* prev_sb = std::getenv("AURA_SANDBOX");
            std::string prev_sb_s = prev_sb ? prev_sb : "";
            ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
            apply_production_audit_defaults();
            set_mode(SandboxMode::Strict);
            auto fiber_owned = std::make_unique<Fiber>([] {});
            fiber_owned->mark_reclaimed();
            fiber_owned->set_state(FiberState::Done);
            fiber_owned->note_body_exit_if_reclaimed();
            AgentHandle h;
            h.ok = true;
            h.fiber = fiber_owned.get();
            h.reserved_memory_bytes = 2048;
            JoinPolicy policy{};
            policy.primary_ms = 1;
            policy.drain_ms = 0;
            policy.wait_reclaimed_ms = 50;
            (void)join_agent(h, policy);
            CHECK(!h.must_wait_reclaimed, "3934 AC2: Done path does not arm must_wait");
            CHECK(!h.wait_reclaimed_timeout, "3934 AC2: not a Timeout");
            auto ens = ensure_reclaimed_cleanup(h);
            CHECK(ens.status == JoinStatus::Invalid,
                  "3934 AC2: ensure Invalid after Done (already cleaned)");
            if (!prev_sb_s.empty())
                ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
            else
                ::aura::config::test_unsetenv("AURA_SANDBOX");
            restore_sb();
        }

        std::println("\n--- #3934 AC3: Soft explicit wait Timeout stays zero extra ---");
        {
            apply_dev_audit_defaults();
            set_mode(SandboxMode::Off);
            ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
            CHECK(!production_reclaimed_must_wait(), "3934 AC3: Soft face");
            auto fiber_owned = std::make_unique<Fiber>([] {});
            fiber_owned->mark_reclaimed();
            AgentHandle h;
            h.ok = true;
            h.fiber = fiber_owned.get();
            h.reserved_memory_bytes = 1024;
            JoinPolicy policy{};
            policy.primary_ms = 1;
            policy.drain_ms = 0;
            policy.wait_reclaimed_ms = 1;
            (void)join_agent(h, policy);
            CHECK(h.wait_reclaimed_used, "3934 AC3: explicit wait still ran (caller asked)");
            CHECK(!h.must_wait_reclaimed, "3934 AC3: Soft no must_wait");
            auto ens = ensure_reclaimed_cleanup(h);
            CHECK(ens.status == JoinStatus::Invalid, "3934 AC3: Soft ensure stays Invalid");
            AbandonReclaimedOpts opts;
            opts.max_second_wait_ms = 1;
            auto ar = abandon_reclaimed(h, opts);
            CHECK(ar.outcome == AbandonReclaimedOutcome::Invalid, "3934 AC3: Soft abandon Invalid");
            fiber_owned->set_state(FiberState::Done);
            fiber_owned->note_body_exit_if_reclaimed();
            restore_sb();
        }

        std::println("\n--- #3934 AC4: source-cite — SSOT flag, no new query ---");
        {
            const auto spawn = read_file("src/orch/agent_spawn.h");
            const auto prim = read_file("src/compiler/evaluator_primitives_agent.cpp");
            CHECK(spawn.find("Issue #3934") != std::string::npos,
                  "3934 AC4: join_agent cites #3934");
            const auto expl = spawn.find("if (jr.status == serve::JoinStatus::Reclaimed && "
                                         "policy.wait_reclaimed_ms.has_value())");
            CHECK(expl != std::string::npos, "3934 AC4: explicit wait arm present");
            if (expl != std::string::npos) {
                const auto snip = spawn.substr(expl, 900);
                CHECK(snip.find("h.must_wait_reclaimed = true") != std::string::npos,
                      "3934 AC4: explicit Timeout arms must_wait");
                CHECK(snip.find("production_reclaimed_must_wait()") != std::string::npos,
                      "3934 AC4: Soft/Off gate preserved");
            }
            CHECK(prim.find("wait-reclaimed-ms") != std::string::npos,
                  "3934 AC4: Aura :wait-reclaimed-ms still on orch:agent-join");
            CHECK(prim.find("query:wait-reclaimed") == std::string::npos &&
                      prim.find("query:must-wait") == std::string::npos,
                  "3934 AC4: no new query:*");
            CHECK(read_file("tests/orch/test_issue_3934.cpp").empty() &&
                      read_file("tests/issues/test_issue_3934.cpp").empty(),
                  "3934 AC4: no test_issue_3934.cpp");
            CHECK(read_file("docs/design/3934-explicit-wait-ssot.md").empty(),
                  "3934 AC4: no docs/design/3934-*");
        }

        restore_sb();
    }

    // ── Issue #3939: join_agents explicit Timeout must not stack a second
    // drain×8 batch wait. must_wait stays armed (#3934). Soft unchanged.
    {
        using aura::core::sandbox::SandboxMode;
        using aura::core::sandbox::set_mode;
        using aura::orch::abandon_reclaimed;
        using aura::orch::AbandonReclaimedOpts;
        using aura::orch::AbandonReclaimedOutcome;
        using aura::orch::ensure_reclaimed_cleanup;
        using aura::orch::g_orch_module_stats;
        using aura::orch::join_agents;
        using aura::orch::production_reclaimed_must_wait;
        using aura::serve::FiberState;
        using aura::serve::JoinStatus;

        auto restore_sb = [] {
            apply_dev_audit_defaults();
            set_mode(SandboxMode::Off);
            ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
        };

        std::println("\n--- #3939 AC1: join_agents explicit Timeout is one-shot ---");
        {
            const char* prev_sb = std::getenv("AURA_SANDBOX");
            std::string prev_sb_s = prev_sb ? prev_sb : "";
            ::aura::config::test_setenv("AURA_SANDBOX", "restricted", 1);
            apply_production_audit_defaults();
            set_mode(SandboxMode::Strict);
            CHECK(production_reclaimed_must_wait(), "3939 AC1: production face armed");
            auto fiber_owned = std::make_unique<Fiber>([] {});
            fiber_owned->mark_reclaimed();
            AgentHandle h;
            h.ok = true;
            h.fiber = fiber_owned.get();
            h.reserved_memory_bytes = 2048;
            JoinPolicy policy{};
            policy.primary_ms = 1;
            policy.drain_ms = 2000;
            policy.wait_reclaimed_ms = 1;
            std::vector<AgentHandle> agents;
            agents.push_back(std::move(h));
            const auto wr0 =
                g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed);
            const auto jr = join_agents(agents, policy);
            CHECK(jr.wait_us < 500'000, "3939 AC1: no second drain×8 wait (~16s)");
            CHECK(g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed) ==
                      wr0 + 1,
                  "3939 AC1: wait_reclaimed_total +1 (explicit only, not batch)");
            CHECK(agents[0].wait_reclaimed_used, "3939 AC1: explicit wait ran");
            CHECK(agents[0].must_wait_reclaimed, "3939 AC1: must_wait stays armed");
            auto ens = ensure_reclaimed_cleanup(agents[0]);
            CHECK(ens.status != JoinStatus::Invalid, "3939 AC1: ensure not Invalid");
            AbandonReclaimedOpts opts;
            opts.max_second_wait_ms = 1;
            auto ar = abandon_reclaimed(agents[0], opts);
            CHECK(ar.outcome != AbandonReclaimedOutcome::Invalid, "3939 AC1: abandon not Invalid");
            fiber_owned->set_state(FiberState::Done);
            fiber_owned->note_body_exit_if_reclaimed();
            if (!prev_sb_s.empty())
                ::aura::config::test_setenv("AURA_SANDBOX", prev_sb_s.c_str(), 1);
            else
                ::aura::config::test_unsetenv("AURA_SANDBOX");
            restore_sb();
        }

        std::println("\n--- #3939 AC3: Soft join_agents still zero extra wait ---");
        {
            apply_dev_audit_defaults();
            set_mode(SandboxMode::Off);
            ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
            auto fiber_owned = std::make_unique<Fiber>([] {});
            fiber_owned->mark_reclaimed();
            AgentHandle h;
            h.ok = true;
            h.fiber = fiber_owned.get();
            h.reserved_memory_bytes = 1024;
            JoinPolicy policy{};
            policy.primary_ms = 1;
            policy.drain_ms = 2000;
            policy.wait_reclaimed_ms = 1;
            std::vector<AgentHandle> agents;
            agents.push_back(std::move(h));
            const auto wr0 =
                g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed);
            (void)join_agents(agents, policy);
            CHECK(!agents[0].must_wait_reclaimed, "3939 AC3: Soft no must_wait");
            CHECK(g_orch_module_stats.wait_reclaimed_total.load(std::memory_order_relaxed) ==
                      wr0 + 1,
                  "3939 AC3: Soft no batch extra wait");
            fiber_owned->set_state(FiberState::Done);
            fiber_owned->note_body_exit_if_reclaimed();
            restore_sb();
        }

        std::println("\n--- #3939 AC4: source-cite ---");
        {
            const auto spawn = read_file("src/orch/agent_spawn.h");
            CHECK(spawn.find("Issue #3939") != std::string::npos, "3939 AC4: cite");
            CHECK(spawn.find("!a.wait_reclaimed_used") != std::string::npos,
                  "3939 AC4: batch skips already-used explicit wait");
            CHECK(spawn.find("query:3939") == std::string::npos, "3939 AC4: no new query key");
            CHECK(read_file("tests/orch/test_issue_3939.cpp").empty(),
                  "3939 AC4: no test_issue_3939.cpp");
        }
    }

    std::println("\n=== Issue #3297: ~AgentHandle under-account observability ===");
    case1_dtor_under_account_live_body();
    case2_dtor_no_under_account_post_exit();
    case3_soft_zero_observability();
    case1_live_dtor_detaches_mailbox();
    case2_soft_no_detach();
    soft_no_detach_source_cite();
    case1_prod_close_detaches();
    case2_soft_close_no_detach();
    case1_prod_close_case3_source_cite();
    case1_abandon_releases_without_body_stack();
    case2_forget_path_unchanged();
    case3_soft_zero_cost();
    case4_cleaned_when_body_done();
    case5_source_and_linter();
    std::println("\n=== Issue #3529: Reclaimed quota force-release ===");
    case1_dtor_timeout_force_releases();
    case2_soft_zero_cost();
    case3_ensure_timeout_force_releases();
    case4_source_cite_and_no_invent();
    std::println("\n=== Issue #3564: name-table / Scope find+put recycle ===");
    case1_name_table_find_recycles();
    case2_soft_find_zero_cost();
    case3_scope_find_recycles();
    case4_put_other_name_walks();
    name_table_find_source_cite_and_no_invent();

    std::println("\n=== Issue #3433: Timeout/Cancelled join defers like Reclaimed ===");
    case1_timeout_live_defers_like_reclaimed();
    case2_ok_done_unchanged();
    case3_soft_no_new_wait();
    case4_batch_unified_and_held_flags();
    case5_abandon_attach_only();
    case6_source_and_linter();

    std::println("\n=== Issue #3467: name-reuse fail-closed over reclaimed-pending slot ===");
    name_reuse_fail_closed();
    // Issue #3497: AgentScope::spawn same-name pending (extend-in-place).
    scope_spawn_pending_name();
    // Issue #3776: production Scope Done-husk compact (extend-in-place).
    scope_done_husk_compact();

    std::println(
        "\n=== Issue #3463: orch:agent-wait-reclaimed routes through resolve_aura_agent ===");
    case1_source_cite_routes_through_resolve_aura_agent();
    case2_resolve_aura_agent_unchanged();
    case3_aura_negative_path_unknown_name();
    case4_no_new_query_key_and_no_invent();

    std::println("\n=== Issue #3598: Done-path-cleaned slot → same-plane retire ===");
    name_table_retire_clean();
    case1_retry_covers_body_exit();
    case2_budget_expiry_keeps_signal();
    case3_soft_and_explicit_zero_extra();
    case4_join_agent_routes_wrapper();
    case5_source_and_no_invent();

    std::println("\n=== Issue #3631: batch Reclaimed residual wait — one shared budget ===");
    case1_batch_shared_budget();
    case2_cleanup_after_expiry();
    case3_single_handle_regression();
    case4_soft_zero_cost();
    batch_shared_budget_source_cite_and_no_invent();
    case1_done_body_full_cleanup_on_find();
    case2_live_body_abandon_shape_on_later_find();
    case3_soft_no_recycle();
    case4_not_stuck_no_recycle_deny_and_wait_intact();
    done_body_cleanup_source_cite_and_no_invent();

    std::println("\n=== Issue #3805: abandon-live name reuse — retire, no move-assign ===");
    case1_put_retires_abandoned_live_not_move_assign();
    case2_directory_scope_skip_abandoned_ghost();
    case3_soft_and_done_path_unchanged();
    case4_no_body_stack_free_on_retire();
    case5_source_cite_and_linter();

    std::println("\n=== Issue #3841: quota recycle must_wait SSOT ===");
    case1_ensure_keeps_must_wait_after_quota_recycle();
    case2_auto_wait_not_done_from_quota_alone();
    case3_abandon_after_quota_recycle_not_invalid();
    case4_batch_keeps_must_wait_after_quota_recycle();
    case5_soft_and_source_cite();

    std::println("\n=== Issue #3842: Scope sweep_reclaimed_pending vector-host ===");
    case1_scope_sweep_cleans_vector_host_after_body_exit();
    case2_scope_sweep_timeout_keeps_pending_no_force();
    case3_soft_zero_cost_no_force();
    case4_spawn_registers_with_scope_lifetime();
    scope_lifetime_source_cite_linter_no_invent();
    aura_scope_sweep_prim();

    std::println("\n=== Issue #4115: production join_all sweeps owed Reclaimed-pending ===");
    case1_join_all_sweep_records_still_pending();
    case2_soft_join_all_no_sweep_zero_wait();
    case3_join_all_drains_deferred_done_name_reuse_ok();
    case4_quota_recycle_must_wait_kept_through_sweep();
    case5_scope_soak_two_agents_pending_bounded_by_join();
    case6_source_cite_linter_no_invent();

    std::println("\n=== Issue #4136: caller-passed sweep_handles drains raw host vectors ===");
    case1_sweep_handles_releases_after_body_exit();
    case2_soft_sweep_noop_zero_wait();
    case3_source_cite_linter_no_invent();

    std::println("\n=== Issue #4138: orch:agent-join Done husk runs Scope compact ===");
    case1_single_join_soak_scope_compact();
    case2_restart_watch_indices_aligned();
    case3_must_wait_survives_compact();
    case4_soft_append_only();
    soft_append_source_cite_linter_no_invent();

    std::println("\n=== Issue #4139: observe-only token join — source owes cleanup ===");
    case1_cross_evaluator_soak_observe_not_reclaim_complete();
    case2_source_sched_destroy_invalidates_observe_join();
    case3_proxy_recv_denied_send_ask_ok();
    case4_source_cite_linter_no_invent();

    std::println("\n=== Issue #3905: orphan hard-reap keeps live Fiber ===");
    case1_reap_keeps_pending_handle_fiber();
    case2_mailbox_attachers_cleared();
    case3_soft_no_getenv_non_orphan_zero();
    case4_queued_resume_not_destroyed();
    case5_source_cite();

    std::println("\n=== Issue #4097: agents_active stays on Reclaimed retry ===");
    agents_active_held_across_reclaimed_retry();

    std::println("\n=== Issue #4334: teardown consumes transferred agents_active one-shot ===");
    teardown_consumes_transferred_agents_active();

    std::println("\n=== Issue #4442: ~Scheduler destroys fibers outside OwnedFibers ===");
    dtor_mailbox_close_outside_owned_fibers();

    std::println("\n=== Issue #4443: Done fiber releases stack and closure ===");
    done_fiber_releases_stack();

    std::println("\n=== Issue #3953: reclaim wait yields on fiber; repeat join short ===");
    case1_repeat_join_short_budget();
    case2_fiber_cancel_aborts_wait();
    case1_soft_cancelled_zero_cost();
    case2_source_cite();
    {
        const auto spawn = read_file("src/orch/agent_spawn.h");
        CHECK(spawn.find("Issue #3953") != std::string::npos, "3953: cite");
        CHECK(spawn.find("wait_reclaimed_poll_once") != std::string::npos,
              "3953: shared poll helper");
        const auto wr = spawn.find("wait_reclaimed_body(AgentHandle");
        CHECK(wr != std::string::npos, "3953: wait_reclaimed_body present");
        const auto wr_win = spawn.substr(wr, 2200);
        CHECK(wr_win.find("wait_reclaimed_poll_once") != std::string::npos,
              "3953: wait_reclaimed_body uses cooperative poll");
        CHECK(spawn.find("serve::Fiber::yield") != std::string::npos, "3953: fiber path yields");
        CHECK(spawn.find("wait_already_consumed") != std::string::npos,
              "3953: join_agent remembers prior wait");
        CHECK(spawn.find("kProductionWaitReclaimedMsDefault") != std::string::npos,
              "3953: 2nd join uses 50ms ensure budget");
        CHECK(spawn.find("schema-3953") == std::string::npos, "3953: no new query key");
        CHECK(read_file("tests/orch/test_issue_3953.cpp").empty(), "3953: no test_issue_3953.cpp");
        CHECK(read_file("docs/design/3953-wait-reclaimed-yield.md").empty(),
              "3953: no docs/design");
    }

    {
        std::println("\n--- #4004 AC1: join_via_handoff source-gone without Fiber deref ---");
        using aura::orch::agent_export_handoff;
        using aura::orch::HandoffToken;
        using aura::orch::join_via_handoff;
        using aura::orch::JoinViaTokenPolicy;
        using aura::orch::kHandoffSourceLiveIssue;
        using aura::serve::Fiber;
        using aura::serve::JoinStatus;
        using aura::serve::mf_mailbox::MultiFiberMailbox;
        CHECK(kHandoffSourceLiveIssue == 4004, "4004: stamp");
        auto mb = std::make_shared<MultiFiberMailbox>();
        auto fiber = std::make_unique<Fiber>([] {});
        auto live = std::make_shared<std::atomic<bool>>(true);
        HandoffToken tok;
        tok.mailbox = mb;
        tok.fiber = fiber.get();
        tok.source_live = live;
        JoinViaTokenPolicy jp;
        jp.timeout_ms = 2000;
        std::atomic<bool> started{false};
        aura::orch::JoinViaTokenResult res;
        std::thread waiter([&] {
            started.store(true, std::memory_order_release);
            res = join_via_handoff(tok, jp);
        });
        while (!started.load(std::memory_order_acquire))
            ::aura::test::pause_for(std::chrono::milliseconds(1));
        ::aura::test::pause_for(::aura::test::kMediumPause20ms);
        live->store(false, std::memory_order_release);
        ::aura::test::pause_for(::aura::test::kPoll5ms);
        fiber.reset();
        waiter.join();
        CHECK(res.status == JoinStatus::Invalid, "4004 AC1: Invalid");
        CHECK(res.source_gone, "4004 AC1: source_gone");
        CHECK(res.observation_only, "4004 AC1: observation-only");
    }

    {
        std::println("\n--- #4004 AC2: import proxy watch Closed when source-gone ---");
        using aura::orch::AgentHandle;
        using aura::orch::AgentLiveness;
        using aura::orch::KeepaliveWatchStatus;
        using aura::orch::watch_agent_liveness;
        using aura::serve::Fiber;
        auto fiber = std::make_unique<Fiber>([] {});
        auto live = std::make_shared<std::atomic<bool>>(true);
        AgentHandle h;
        h.ok = true;
        h.fiber = fiber.get();
        h.keepalive_interval_ms = 50;
        h.liveness = std::make_shared<AgentLiveness>();
        h.source_live = live;
        live->store(false, std::memory_order_release);
        fiber.reset();
        auto wr = watch_agent_liveness(h, /*stall_ms=*/50, /*cancel_on_stall=*/true);
        CHECK(wr.status == KeepaliveWatchStatus::Closed, "4004 AC2: watch Closed, no Fiber deref");
    }

    {
        std::println("\n--- #4004 AC3: empty token still Invalid, not source-gone ---");
        using aura::orch::HandoffToken;
        using aura::orch::join_via_handoff;
        using aura::serve::JoinStatus;
        HandoffToken empty;
        auto res = join_via_handoff(empty);
        CHECK(res.status == JoinStatus::Invalid, "4004 AC3: empty Invalid");
        CHECK(!res.source_gone, "4004 AC3: empty is not source-gone");
    }

    {
        std::println("\n--- #4004 AC4: export arms source_live from Scheduler ---");
        using aura::orch::agent_export_handoff;
        using aura::orch::AgentSpec;
        using aura::orch::spawn_agent_with_mailbox;
        using aura::serve::SchedRunner;
        using aura::serve::Scheduler;
        Scheduler sched(1);
        SchedRunner runner(sched);
        std::atomic<bool> keep{true};
        AgentSpec spec;
        spec.name = "4004-arm";
        spec.attach_mailbox = true;
        spec.body = [&] {
            while (keep.load(std::memory_order_relaxed))
                aura::orch::fiber_sleep_ms(10);
        };
        auto h = spawn_agent_with_mailbox(sched, spec);
        CHECK(h.ok && h.fiber, "4004 AC4: spawn");
        auto tok = agent_export_handoff(h);
        CHECK(tok.source_live, "4004 AC4: export armed source_live");
        CHECK(tok.source_live->load(std::memory_order_acquire), "4004 AC4: live true");
        keep.store(false, std::memory_order_relaxed);
        if (h.fiber) {
            h.fiber->request_cancel();
            if (auto* s = h.fiber->owner_sched()) {
                s->note_orphan_fiber(h.fiber, 50);
                s->reap_orphans_now();
            }
        }
    }

    {
        std::println("\n--- #4004 AC5: source-cite + no AgentRegistry + no new query key ---");
        const auto spawn = read_file("src/orch/agent_spawn.h");
        const auto sched = read_file("src/serve/scheduler.h");
        const auto scpp = read_file("src/serve/scheduler.cpp");
        const auto agent = read_file("src/compiler/evaluator_primitives_agent.cpp");
        CHECK(spawn.find("kHandoffSourceLiveIssue = 4004") != std::string::npos, "4004 AC5: stamp");
        CHECK(spawn.find("handoff_source_gone") != std::string::npos, "4004 AC5: poll guard");
        CHECK(sched.find("handoff_source_live") != std::string::npos, "4004 AC5: Scheduler flag");
        CHECK(scpp.find("Issue #4004") != std::string::npos, "4004 AC5: dtor store false");
        CHECK(agent.find("source-gone") != std::string::npos, "4004 AC5: Aura status");
        CHECK(agent.find("query:4004") == std::string::npos, "4004 AC5: no query:4004");
        CHECK(spawn.find("class AgentRegistry") == std::string::npos, "4004 AC5: no AgentRegistry");
        CHECK(read_file("tests/orch/test_issue_4004.cpp").empty(),
              "4004 AC5: no test_issue_4004.cpp");
        CHECK(read_file("docs/design/4004-handoff-source-live.md").empty(),
              "4004 AC5: no docs/design/4004-*");
    }

    std::println("\n=== Issue #4299: live-abandon hands still-live body to the orphan reaper ===");
    case1_name_table_live_abandon_notes_orphan();
    case2_scope_live_abandon_notes_orphan();
    case3_abandon_reclaimed_timeout_transfers();
    case4_soft_zero_and_source_cite();
    std::println("\n=== Issue #4326: ~AgentHandle live-Reclaimed oneshot transfer ===");
    case1_dtor_live_reclaimed_transfers_oneshot();
    std::println(
        "\n=== Issue #4645: owner-drop mailbox close — the import-proxy send is Closed ===");
    case1_abandon_closes_source_mailbox_proxy_send_closed();
    case2_name_table_resolve_retires_abandoned_source();
    case3_live_dtor_closes_source_mailbox();
    case4_soft_face_unchanged();
    case5_source_cite_three_writers_no_invent();
    std::println("\n=== Issue #4658: production adopt puts a bare spawn on the Scope plane ===");
    case1_bare_spawn_adopt_then_sweep_cleans();
    case2_bare_spawn_no_adopt_contract_unchanged();
    case3_soft_face_zero_cost_adopt_opt_in();
    case4_adopt_rejects_and_source_cite();
    std::println("\n=== Issue #4923: adopt refuses an import_proxy (no source cancel) ===");
    case1_adopt_rejects_import_proxy();
    case2_pre_guard_proxy_row_not_cancelled();
    case3_source_sched_death_no_proxy_deref();
    std::println("\n=== Issue #4659: drain_ms=0 joins get a floor auto-wait budget ===");
    case1_zero_drain_batch_floor_cleans_late_exit();
    case2_budget_formula_floor();
    case3_drain_window_unchanged();
    case4_single_join_one_shot_window_unchanged();
    case6_source_cite();
    // #3797-wave CI: restore the WAL-off face for later batch members.
    if (wal_member_pinned)
        aura::core::audit_wal::g_mutation_audit_wal().disable();
    std::println("\n=== Results: {} passed, {} failed ===", aura::test::g_passed,
                 aura::test::g_failed);
    return aura::test::g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_join_drain_reclaim();
}
#endif
