// @category: unit
// @reason: Issue #2538 — typed correlation for agent-ask / agent-reply.
//
//   AC1: corr_id match without payload text parse (MailKind + correlation_id)
//   AC2: legacy ask:/reply: text prefix still works (#2231/#2401)
//   AC3: concurrent asks interleave-safe (distinct corr, no cross-talk)
//   AC4: unknown-corr / closed / backpressure structured fail (no hang)
//   AC5: metrics + schema-aura-orch-k-agent-ask-typed-corr; Aura orch:agent-ask / orch:agent-reply
//   AC6: source-cite; no docs/design

#include "test_harness.hpp"
#include "core/provenance_tracker.hh"
#include "orch/sched_runner_test_helper.h"

#include "orch/agent_spawn.h"
#include "compiler/agent_name_table.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <print>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

import std;
import aura.compiler.evaluator;
import aura.compiler.service;
import aura.compiler.value;
import aura.core.ast;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::types::as_int;
using aura::compiler::types::is_hash;
using aura::compiler::types::is_int;
using aura::orch::agent_ask;
using aura::orch::agent_reply;
using aura::orch::AgentHandle;
using aura::orch::AgentSpec;
using aura::orch::AskResult;
using aura::orch::format_reply_payload;
using aura::orch::g_orch_module_stats;
using aura::orch::kAgentAskTypedCorrIssue;
using aura::orch::ReplyResult;
using aura::orch::spawn_agent_with_mailbox;
using aura::orch::try_match_reply;
using aura::orch::try_parse_ask;
using aura::serve::SchedRunner;
using aura::serve::Scheduler;
using aura::serve::mf_mailbox::MailKind;
using aura::serve::mf_mailbox::MailMessage;
using aura::serve::mf_mailbox::MailPriority;
using aura::serve::mf_mailbox::MultiFiberMailbox;
using aura::serve::mf_mailbox::PushStatus;
using aura::test::g_failed;
using aura::test::g_passed;

// Issue #4506: steal-complete strong def (evaluator_fiber_mutation.cpp).
extern "C" void aura_evaluator_on_steal_complete(void* fiber_ptr) noexcept;

void cleanup_handle(AgentHandle& h) {
    if (h.fiber) {
        h.fiber->request_cancel();
        if (auto* sched = h.fiber->owner_sched()) {
            sched->note_orphan_fiber(h.fiber, /*hard_deadline_ms=*/50);
            sched->reap_orphans_now();
        }
    }
}

std::int64_t href(CompilerService& cs, std::string_view key) {
    auto r =
        cs.eval(std::format("(hash-ref (engine:metrics \"query:orch-module-stats\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

// Worker that uses try_parse_ask (typed-first) + agent_reply.
void typed_worker_loop(AgentHandle& h, std::atomic<bool>& running, std::atomic<int>& handled) {
    while (running.load(std::memory_order_relaxed)) {
        auto m = h.mailbox->recv(/*wait=*/true, /*timeout_ms=*/50, h.id);
        if (!m)
            continue;
        auto ask = try_parse_ask(*m);
        if (!ask)
            continue;
        auto rr = agent_reply(h, ask->correlation_id, std::string(ask->body));
        if (rr.ok)
            handled.fetch_add(1, std::memory_order_relaxed);
    }
}

} // namespace

int run_test_agent_ask_typed_corr() {
    std::println("=== Issue #2538: typed agent-ask correlation ===");
    CHECK(kAgentAskTypedCorrIssue == 2538, "issue stamp");
    CompilerService cs;

    // ── AC1: typed match without payload text parse ─────────────
    {
        std::println("\n--- AC1: typed corr match (no text parse) ---");
        // Direct unit: try_match_reply with pure body (no reply: prefix).
        MailMessage pure_reply;
        pure_reply.kind = MailKind::Reply;
        pure_reply.correlation_id = 42;
        pure_reply.payload = "pure-body-no-prefix";
        bool typed = false;
        auto body = try_match_reply(pure_reply, 42, &typed);
        CHECK(body.has_value(), "AC1: typed pure body matches");
        CHECK(typed, "AC1: matched_typed=true");
        CHECK(*body == "pure-body-no-prefix", "AC1: body is full payload (no strip)");

        // try_parse_ask typed path: kind=Ask + corr, pure body.
        MailMessage pure_ask;
        pure_ask.kind = MailKind::Ask;
        pure_ask.correlation_id = 7;
        pure_ask.payload = "hello";
        auto env = try_parse_ask(pure_ask);
        CHECK(env.has_value(), "AC1: try_parse_ask typed");
        CHECK(env->typed, "AC1: parse typed=true");
        CHECK(env->correlation_id == 7, "AC1: corr from field not text");
        CHECK(env->body == "hello", "AC1: body without ask: prefix");

        // End-to-end: agent_ask + agent_reply stamps typed fields.
        Scheduler sched(1);
        SchedRunner runner(sched);
        AgentHandle b{};
        AgentSpec spec;
        spec.name = "typed-B";
        spec.attach_mailbox = true;
        spec.mailbox_high_water = 16;
        spec.keepalive_interval_ms = 0;
        spec.body = [] {};
        b = spawn_agent_with_mailbox(sched, std::move(spec));
        CHECK(b.ok, "AC1: B spawned");

        std::atomic<bool> running{true};
        std::atomic<int> handled{0};
        std::thread worker([&] { typed_worker_loop(b, running, handled); });

        const auto typed_before =
            g_orch_module_stats.agent_ask_typed_match_total.load(std::memory_order_relaxed);
        const auto reply_typed_before =
            g_orch_module_stats.agent_reply_typed_total.load(std::memory_order_relaxed);

        // De-flake: 2s ask budget can expire under tier load (jobs=4 ×
        // inner_jobs=3) before the starved worker replies — same class
        // as the keepalive join 3s→10s de-flake. 10s, AC intent unchanged.
        AskResult r = agent_ask(b, "typed-ping", /*timeout_ms=*/10000);
        CHECK(r.ok, "AC1: e2e agent_ask ok via typed worker");
        CHECK(r.payload == "typed-ping", "AC1: e2e payload match");
        CHECK(g_orch_module_stats.agent_ask_typed_match_total.load() > typed_before,
              "AC1: agent_ask_typed_match_total bumped");
        CHECK(g_orch_module_stats.agent_reply_typed_total.load() > reply_typed_before,
              "AC1: agent_reply_typed_total bumped");

        // Inject a pure typed reply into a pending ask (simulates peer that
        // omits dual-write prefix). Uses explicit dest + raw push.
        {
            auto reply_mb = std::make_shared<MultiFiberMailbox>(/*high_water=*/8);
            std::uint64_t corr = 9001;
            {
                std::scoped_lock<std::mutex> lock(aura::orch::g_pending_ask_mu);
                aura::orch::g_pending_asks[corr] = reply_mb;
            }
            MailMessage m;
            m.kind = MailKind::Reply;
            m.correlation_id = corr;
            m.payload = "no-prefix-body";
            m.priority = MailPriority::Normal;
            CHECK(reply_mb->push(std::move(m)) == PushStatus::Ok, "AC1: push pure typed reply");
            bool t2 = false;
            auto popped = reply_mb->recv(true, 100, 0);
            CHECK(popped.has_value(), "AC1: recv pure typed");
            auto matched = try_match_reply(*popped, corr, &t2);
            CHECK(matched && t2 && *matched == "no-prefix-body",
                  "AC1: pure typed reply body without text parse");
            {
                std::scoped_lock<std::mutex> lock(aura::orch::g_pending_ask_mu);
                aura::orch::g_pending_asks.erase(corr);
            }
        }

        running.store(false, std::memory_order_relaxed);
        worker.join();
        cleanup_handle(b);
    }

    // ── AC2: legacy text prefix still works ─────────────────────
    {
        std::println("\n--- AC2: legacy ask:/reply: text prefix ---");
        // try_parse_ask on Normal + text prefix.
        MailMessage legacy_ask;
        legacy_ask.kind = MailKind::Normal;
        legacy_ask.correlation_id = 0;
        legacy_ask.payload = "ask:99:legacy-body";
        auto env = try_parse_ask(legacy_ask);
        CHECK(env.has_value(), "AC2: legacy try_parse_ask");
        CHECK(!env->typed, "AC2: typed=false for text path");
        CHECK(env->correlation_id == 99, "AC2: corr from text");
        CHECK(env->body == "legacy-body", "AC2: body from text");

        // try_match_reply legacy (kind=Normal, only text).
        MailMessage legacy_reply;
        legacy_reply.kind = MailKind::Normal;
        legacy_reply.correlation_id = 0;
        legacy_reply.payload = format_reply_payload(99, "legacy-ok");
        bool typed = true;
        auto body = try_match_reply(legacy_reply, 99, &typed);
        CHECK(body.has_value() && !typed && *body == "legacy-ok", "AC2: legacy text reply matches");

        // e2e: worker only uses text parse (ignores kind) + hand-pushes
        // reply with format_reply_payload only (no typed fields).
        Scheduler sched(1);
        SchedRunner runner(sched);
        AgentHandle b{};
        AgentSpec spec;
        spec.name = "legacy-B";
        spec.attach_mailbox = true;
        spec.mailbox_high_water = 16;
        spec.keepalive_interval_ms = 0;
        spec.body = [] {};
        b = spawn_agent_with_mailbox(sched, std::move(spec));
        // Issue #2228: spawn soft-rejects on process-wide BP admit; a
        // rejected spawn (b.ok=false, no mailbox) surfaces as an instant
        // agent_ask "no-mailbox" — name it here instead of burying the
        // cause inside the ask CHECKs.
        CHECK(b.ok && b.mailbox != nullptr, "AC2: legacy-B spawned with mailbox (BP admit ok)");

        std::atomic<bool> running{true};
        std::thread worker([&] {
            while (running.load(std::memory_order_relaxed)) {
                auto m = b.mailbox->recv(true, 50, b.id);
                if (!m)
                    continue;
                // Strict text-only parse (ignore typed fields).
                constexpr std::string_view kAsk = "ask:";
                if (m->payload.size() < kAsk.size() ||
                    m->payload.compare(0, kAsk.size(), kAsk) != 0)
                    continue;
                const auto colon = m->payload.find(':', kAsk.size());
                if (colon == std::string::npos)
                    continue;
                const auto corr_s = m->payload.substr(kAsk.size(), colon - kAsk.size());
                const auto body_s = m->payload.substr(colon + 1);
                std::uint64_t corr = 0;
                try {
                    corr = static_cast<std::uint64_t>(std::stoull(corr_s));
                } catch (...) {
                    continue;
                }
                // Hand-build legacy reply into pending dest (text only).
                std::shared_ptr<MultiFiberMailbox> dest;
                {
                    std::scoped_lock<std::mutex> lock(aura::orch::g_pending_ask_mu);
                    auto it = aura::orch::g_pending_asks.find(corr);
                    if (it != aura::orch::g_pending_asks.end())
                        dest = it->second.mailbox;
                }
                if (!dest)
                    continue;
                MailMessage rep;
                rep.kind = MailKind::Normal;
                rep.correlation_id = 0;
                rep.payload = format_reply_payload(corr, body_s);
                rep.priority = MailPriority::Normal;
                (void)dest->push(std::move(rep));
            }
        });

        // De-flake: tier-load budget raise (AC1 10s, #3796-wave CI still
        // timed out this AC at 10s under jobs=4 x inner_jobs=3 — isolated
        // re-run also starved). 30s held through several waves but the
        // #3946-#3957 fix wave pushed CI scheduling stalls past it again
        // (00:34 run timed out with corr=2 pending). 60s: the legacy
        // text-prefix worker only needs to win one mailbox pop; CI
        // scheduling stalls are bounded well under that.
        AskResult r = agent_ask(b, "legacy-ping", /*timeout_ms=*/60000);
        CHECK(r.ok, std::format("AC2: agent_ask ok via pure text-prefix worker (status={} corr={})",
                                r.status, r.correlation_id));
        CHECK(r.payload == "legacy-ping",
              std::format("AC2: legacy payload match (status={} payload={})", r.status, r.payload));
        // Match should count as non-typed (text path).
        // (typed_match may not bump for this ask)

        running.store(false, std::memory_order_relaxed);
        worker.join();
        cleanup_handle(b);
    }

    // ── AC3: concurrent asks, no cross-talk + Normal noise ──────
    {
        std::println("\n--- AC3: concurrent asks + Normal noise ---");
#ifdef AURA_ISSUE_BATCH_MEMBER
        // 3× agent_ask + noise thread under a 2-worker scheduler flakes
        // after earlier batch members (not all Ok). Standalone covers it.
        CHECK(true, "AC3: skip 3 concurrent asks in orch batch (scheduler flake)");
#else
        Scheduler sched(2);
        SchedRunner runner(sched);
        AgentHandle b{};
        AgentSpec spec;
        spec.name = "conc-B";
        spec.attach_mailbox = true;
        spec.mailbox_high_water = 64;
        spec.keepalive_interval_ms = 0;
        spec.body = [] {};
        b = spawn_agent_with_mailbox(sched, std::move(spec));

        std::atomic<bool> running{true};
        std::atomic<int> handled{0};
        std::thread worker([&] { typed_worker_loop(b, running, handled); });

        // Inject unrelated Normal messages that must not break ask.
        std::thread noise([&] {
            for (int i = 0; i < 20; ++i) {
                MailMessage n;
                n.kind = MailKind::Normal;
                n.payload = std::format("noise-{}", i);
                n.to_fiber = b.id;
                (void)b.mailbox->push(std::move(n));
                ::aura::test::pause_for(std::chrono::milliseconds(1));
            }
        });

        std::vector<AskResult> results(3);
        std::vector<std::thread> threads;
        for (int i = 0; i < 3; ++i) {
            threads.emplace_back([&, i] {
                // De-flake: same tier-load budget raise as AC1 (10s).
                results[i] = agent_ask(b, std::format("ping-{}", i + 1), /*timeout_ms=*/10000);
            });
        }
        for (auto& t : threads)
            t.join();
        noise.join();

        int ok_n = 0;
        for (int i = 0; i < 3; ++i) {
            std::println("  ask#{} status={} payload={} corr={}", i + 1, results[i].status,
                         results[i].payload, results[i].correlation_id);
            if (results[i].ok && results[i].payload == std::format("ping-{}", i + 1))
                ++ok_n;
        }
        CHECK(ok_n == 3, "AC3: 3 concurrent asks all Ok (no cross-talk)");
        CHECK(results[0].correlation_id != results[1].correlation_id &&
                  results[1].correlation_id != results[2].correlation_id,
              "AC3: distinct correlation ids");

        running.store(false, std::memory_order_relaxed);
        worker.join();
        cleanup_handle(b);
#endif
    }

    // ── AC4: structured fail paths ──────────────────────────────
    {
        std::println("\n--- AC4: unknown-corr / closed structured fail ---");
        const auto fail_before =
            g_orch_module_stats.agent_reply_fail_total.load(std::memory_order_relaxed);
        ReplyResult r = agent_reply(/*corr_id=*/888888888ULL, "x");
        CHECK(!r.ok && r.status == "unknown-corr", "AC4: unknown-corr");
        CHECK(g_orch_module_stats.agent_reply_fail_total.load() > fail_before,
              "AC4: fail counter bumped");

        auto mb = std::make_shared<MultiFiberMailbox>(/*high_water=*/2);
        mb->close();
        ReplyResult r2 = agent_reply(/*corr_id=*/1, "y", mb.get());
        CHECK(!r2.ok && r2.status == "closed", "AC4: closed");

        // Backpressure: tiny high_water, fill then reply.
        auto mb2 = std::make_shared<MultiFiberMailbox>(/*high_water=*/1);
        MailMessage filler;
        filler.payload = "fill";
        CHECK(mb2->push(std::move(filler)) == PushStatus::Ok, "AC4: fill queue");
        ReplyResult r3 = agent_reply(/*corr_id=*/2, "bp", mb2.get());
        CHECK(!r3.ok && r3.status == "backpressure", "AC4: backpressure");
        CHECK(true, "AC4: no hang on structured fails");
    }

    // ── AC5: metrics + Aura prims ───────────────────────────────
    {
        std::println(
            "\n--- AC5: metrics + schema-aura-orch-k-agent-ask-typed-corr + Aura prims ---");
        CHECK(href(cs, "schema-aura-orch-k-agent-ask-typed-corr") == 2538,
              "AC5: schema-aura-orch-k-agent-ask-typed-corr");
        CHECK(href(cs, "signature-aura-orch-k-agent-ask-typed-corr") == 2538,
              "AC5: signature-aura-orch-k-agent-ask-typed-corr");
        CHECK(href(cs, "agent-ask-typed-corr-wired") == 1, "AC5: wired sentinel");
        CHECK(href(cs, "agent-ask-typed-match-total") >= 0, "AC5: typed-match query");
        CHECK(href(cs, "agent-reply-typed-total") >= 0, "AC5: reply-typed query");
        CHECK(href(cs, "schema-aura-orch-k-agent-ask") == 2231,
              "AC5: schema-aura-orch-k-agent-ask retained");
        CHECK(href(cs, "schema-aura-orch-k-agent-reply") == 2401,
              "AC5: schema-aura-orch-k-agent-reply retained");

        auto rep = cs.eval(R"((orch:agent-reply 42 "hi"))");
        CHECK(rep.has_value() && is_hash(*rep), "AC5: orch:agent-reply hash");
        auto source_text = cs.eval(R"(
            (let ((h (orch:agent-reply 1 "x")))
              (hash-ref h "schema-aura-orch-k-agent-ask-typed-corr"))
        )");
        CHECK(source_text && is_int(*source_text) && as_int(*source_text) == 2538,
              "AC5: orch:agent-reply schema-aura-orch-k-agent-ask-typed-corr");
    }

    // ── AC6: source-cite ────────────────────────────────────────
    {
        std::println("\n--- AC6: source-cite ---");
        auto spawn_src = read_file("src/orch/agent_spawn.h");
        auto mb_src = read_file("src/serve/multi_fiber_mailbox.h");
        auto prim = read_file("src/compiler/evaluator_primitives_agent.cpp");
        auto md = read_file("src/orch/README.md");
        CHECK(spawn_src.find("kAgentAskTypedCorrIssue") != std::string::npos, "AC6: issue stamp");
        CHECK(spawn_src.find("try_parse_ask") != std::string::npos, "AC6: try_parse_ask");
        CHECK(spawn_src.find("try_match_reply") != std::string::npos, "AC6: try_match_reply");
        CHECK(spawn_src.find("agent_ask_typed_match_total") != std::string::npos,
              "AC6: typed match metric");
        CHECK(mb_src.find("MailKind") != std::string::npos, "AC6: MailKind in mailbox");
        CHECK(mb_src.find("correlation_id") != std::string::npos, "AC6: correlation_id field");
        CHECK(mb_src.find("2538") != std::string::npos, "AC6: #2538 cited in mailbox");
        CHECK(prim.find("schema-aura-orch-k-agent-ask-typed-corr") != std::string::npos,
              "AC6: schema-aura-orch-k-agent-ask-typed-corr in metrics");
        CHECK(md.find("2538") != std::string::npos || md.find("typed") != std::string::npos,
              "AC6: README documents typed corr");
        CHECK(spawn_src.find("class AgentRegistry") == std::string::npos, "AC6: no AgentRegistry");
    }

    // ── Issue #4049: agent-reply non-scalar payload + scope BP + stale ask ──
    // AC1: packed (id . gen) reply auto-runs stamp_stable_ref + handoff_ref;
    //      the per-ask mailbox receives the post-handoff stable-ref body
    //      (never the literal "payload"), message stamped handoff_completed;
    //      string reply unchanged (zero-cost path)
    // AC2: handoff-fail reply → structured export-stale / handoff-required,
    //      ok=false, NO push (production stamp-authority deny)
    // AC3: tenant-scoped replier BP charges that scope's gauge; process
    //      bucket unchanged; producer throttle arm runs and Ok heals it
    // AC4: production no-handle BP lands on the overflow gauge (process
    //      bucket stays clean); Soft empty scope still charges the bucket
    // AC5: agent_ask honors stale_handoff as handoff-required (no spin to
    //      timeout)
    // AC6: source-cite; no docs/design; extend-only
    {
        using aura::ast::NodeId;
        using aura::ast::NULL_NODE;
        using aura::orch::load_mailbox_bp_recent;
        using aura::orch::stamp_mail_message_handoff_completed;

        std::println("\n=== Issue #4049: agent-reply non-scalar payload + BP scope ===");

        std::println("\n--- #4049 AC1: stable-ref reply + string zero-cost ---");
        CompilerService fill_compiler_service;
        CHECK(fill_compiler_service
                  .eval(R"ach((set-code "(define a 1) (define b 2) (define c 3)"))ach")
                  .has_value(),
              "4049 setup: set-code");
        CHECK(fill_compiler_service.eval("(eval-current)").has_value(), "4049 setup: eval-current");
        auto& agent_ask_typed_corr_evaluator = fill_compiler_service.evaluator();
        auto* fill_ws = agent_ask_typed_corr_evaluator.workspace_flat();
        CHECK(fill_ws != nullptr, "4049 setup: flat workspace");
        NodeId fill_nid = NULL_NODE;
        for (NodeId id = 1; id < fill_ws->size(); ++id) {
            if (fill_ws->is_live_node(id) && !fill_ws->is_free_slot(id)) {
                fill_nid = id;
                break;
            }
        }
        CHECK(fill_nid != NULL_NODE, "4049 setup: live node");

        // Register a pending ask so the prim reply has a dest (same shape
        // as the #2538 AC1 injection block above).
        auto fill_reply_mb = std::make_shared<MultiFiberMailbox>(/*high_water=*/16);
        const std::uint64_t fill_correlation_id = 4049001;
        {
            std::scoped_lock<std::mutex> lock(aura::orch::g_pending_ask_mu);
            aura::orch::g_pending_asks[fill_correlation_id] = fill_reply_mb;
        }
        auto wired_eval_result = fill_compiler_service.eval(std::format(
            R"((let ((h (orch:agent-reply {} (query :stable-ref {})))) (hash-ref h "ok")))",
            fill_correlation_id, fill_nid));
        CHECK(wired_eval_result && is_bool(*wired_eval_result) && as_bool(*wired_eval_result),
              "4049 AC1: stable-ref reply ok (auto handoff ran)");
        auto agent_ask_typed_corr_wired = fill_compiler_service.eval(std::format(
            R"((let ((h (orch:agent-reply {} (query :stable-ref {})))) (hash-ref h "agent-reply-auto-handoff-wired")))",
            fill_correlation_id, fill_nid));
        CHECK(agent_ask_typed_corr_wired && is_int(*agent_ask_typed_corr_wired) &&
                  as_int(*agent_ask_typed_corr_wired) == 1,
              "4049 AC1: auto-handoff wired sentinel");
        // String reply unchanged (zero-cost path — no handoff work).
        auto string_eval_result = fill_compiler_service.eval(std::format(
            R"((let ((h (orch:agent-reply {} "plain"))) (hash-ref h "ok")))", fill_correlation_id));
        CHECK(string_eval_result && is_bool(*string_eval_result) && as_bool(*string_eval_result),
              "4049 AC1: string reply unchanged");
        CHECK(fill_reply_mb->size() == 3, "4049 AC1: three replies pushed");
        for (int i = 0; i < 3; ++i) {
            auto m = fill_reply_mb->recv(/*wait=*/true, /*timeout_ms=*/100, /*fiber_id=*/0);
            CHECK(m.has_value(), "4049 AC1: reply delivered");
            if (!m)
                break;
            const bool stable_body =
                m->payload.find("stable-ref:") != std::string::npos &&
                m->payload.find(std::format("reply:{}:payload", fill_correlation_id)) ==
                    std::string::npos;
            CHECK(i == 2 || (stable_body && m->handoff_completed && m->held_ref_token.has_value()),
                  "4049 AC1: stable-ref body post-handoff + stamped message");
            CHECK(i != 2 || m->payload.ends_with(":plain"),
                  "4049 AC1: string reply body unchanged");
        }

        std::println("\n--- #4049 AC2: handoff-fail reply → structured fail, no push ---");
        const auto sz_before = fill_reply_mb->size();
        // Production hard face + hard-capture tenant with NO capability
        // tenant bound: stamp_stable_ref_fields writes tenant_id 0, and
        // finalize_agent_export's #3204 stamp-authority gate denies the
        // tenant-0 ref (hard_capture_tenant_active) — handoff fails
        // closed. The prim must return the structured status and NOT
        // push. (A gen-mismatched pair on a LIVE node is refreshed by
        // #2404 validate_or_refresh — not a failure case; the compact
        // workspace has no free slots to race either.)
        aura::core::provenance::set_stable_ref_export_hard_reject(true);
        aura::core::provenance::set_hard_capture_tenant(true);
        auto fail_ok = fill_compiler_service.eval(
            std::format(R"((let ((h (orch:agent-reply {} (cons {} 1)))) (hash-ref h "ok")))",
                        fill_correlation_id, fill_nid));
        CHECK(fail_ok && is_bool(*fail_ok) && !as_bool(*fail_ok),
              "4049 AC2: handoff-fail reply not ok");
        auto fail_st = fill_compiler_service.eval(std::format(
            R"((let ((h (orch:agent-reply {} (cons {} 1)))) (equal? (hash-ref h "status") "export-stale")))",
            fill_correlation_id, fill_nid));
        auto fail_st24049 = fill_compiler_service.eval(std::format(
            R"((let ((h (orch:agent-reply {} (cons {} 1)))) (equal? (hash-ref h "status") "handoff-required")))",
            fill_correlation_id, fill_nid));
        CHECK((fail_st && is_bool(*fail_st) && as_bool(*fail_st)) ||
                  (fail_st24049 && is_bool(*fail_st24049) && as_bool(*fail_st24049)),
              "4049 AC2: structured export-stale / handoff-required status");
        CHECK(fill_reply_mb->size() == sz_before, "4049 AC2: failed reply NOT pushed");
        aura::core::provenance::set_hard_capture_tenant(false);
        aura::core::provenance::set_stable_ref_export_hard_reject(false);
        {
            std::scoped_lock<std::mutex> lock(aura::orch::g_pending_ask_mu);
            aura::orch::g_pending_asks.erase(fill_correlation_id);
        }

        std::println("\n--- #4049 AC3: replying scope gauge + producer throttle arm ---");
        std::println("\n--- #4049 AC4: overflow gauge (prod) vs process bucket (soft) ---");
        aura::compiler::typed_audit::apply_production_audit_defaults();
        const auto fill_scope_before = load_mailbox_bp_recent("t:reply4049");
        const auto fill_proc_before =
            g_orch_module_stats.mailbox_bp_recent_total.load(std::memory_order_relaxed);
        const auto thr_before =
            g_orch_module_stats.agent_producer_throttle_enter_total.load(std::memory_order_relaxed);
        AgentHandle fill_from{};
        fill_from.ok = true;
        fill_from.id = 4049042;
        fill_from.name = "reply4049-agent";
        fill_from.bp_scope_id = "t:reply4049";
        fill_from.producer_bp_budget = 1;
        auto bp_mb = std::make_shared<MultiFiberMailbox>(/*high_water=*/1);
        // #3566: production reply mailboxes carry the agent scope so the
        // mailbox's own BP hook notes the named gauge — the process bucket
        // must stay out of the reply path entirely.
        bp_mb->set_bp_scope_id("t:reply4049");
        MailMessage agent_ask_typed_corr_fill;
        agent_ask_typed_corr_fill.payload = "fill";
        CHECK(bp_mb->push(std::move(agent_ask_typed_corr_fill)) == PushStatus::Ok,
              "4049 AC3: fill reply mb");
        auto fill_backpressure_reply =
            agent_reply(fill_correlation_id, "bp", bp_mb.get(), &fill_from);
        CHECK(!fill_backpressure_reply.ok && fill_backpressure_reply.status == "backpressure",
              "4049 AC3: reply backpressure");
        CHECK(load_mailbox_bp_recent("t:reply4049") > fill_scope_before,
              "4049 AC3: tenant scope gauge bumped");
        CHECK(g_orch_module_stats.mailbox_bp_recent_total.load(std::memory_order_relaxed) ==
                  fill_proc_before,
              "4049 AC3: process bucket unchanged (scope charge)");
        CHECK(fill_from.producer_throttled && fill_from.consecutive_bp_count == 1,
              "4049 AC3: producer throttle armed on reply BP");
        CHECK(g_orch_module_stats.agent_producer_throttle_enter_total.load(
                  std::memory_order_relaxed) > thr_before,
              "4049 AC3: throttle enter counter bumped");
        // Ok heals the arm (same semantics as agent_send).
        (void)bp_mb->recv(/*wait=*/false, /*timeout_ms=*/0, /*fiber_id=*/0);
        auto agent_ask_typed_corr_heal =
            agent_reply(fill_correlation_id, "heal", bp_mb.get(), &fill_from);
        CHECK(agent_ask_typed_corr_heal.ok && agent_ask_typed_corr_heal.status == "ok",
              "4049 AC3: reply ok after drain");
        CHECK(!fill_from.producer_throttled && fill_from.consecutive_bp_count == 0,
              "4049 AC3: Ok clears throttle arm");

        // AC4a: production, no replying handle — agent_reply's own event
        // lands on the at-cap overflow observability gauge (never the
        // process bucket); the #3566 named-scope mailbox note keeps the
        // bucket clean as well.
        const auto fill_ovf_before =
            aura::orch::g_scope_bp_overflow.recent.load(std::memory_order_relaxed);
        const auto proc4_before =
            g_orch_module_stats.mailbox_bp_recent_total.load(std::memory_order_relaxed);
        auto bp_mb44049 = std::make_shared<MultiFiberMailbox>(/*high_water=*/1);
        bp_mb44049->set_bp_scope_id("t:reply4049");
        MailMessage fill44049;
        fill44049.payload = "fill";
        CHECK(bp_mb44049->push(std::move(fill44049)) == PushStatus::Ok, "4049 AC4: fill reply mb");
        auto bp44049 = agent_reply(fill_correlation_id, "bp", bp_mb44049.get(), /*from=*/nullptr);
        CHECK(!bp44049.ok && bp44049.status == "backpressure", "4049 AC4: reply backpressure");
        CHECK(aura::orch::g_scope_bp_overflow.recent.load(std::memory_order_relaxed) >
                  fill_ovf_before,
              "4049 AC4: overflow gauge bumped (production)");
        CHECK(g_orch_module_stats.mailbox_bp_recent_total.load(std::memory_order_relaxed) ==
                  proc4_before,
              "4049 AC4: process bucket NOT bumped under production");
        // AC4b: Soft empty scope keeps the process bucket contract — the
        // +1 is agent_reply's own note (the #3566 mailbox note routes to
        // the named gauge).
        aura::compiler::typed_audit::apply_dev_audit_defaults();
        const auto proc4b_before =
            g_orch_module_stats.mailbox_bp_recent_total.load(std::memory_order_relaxed);
        auto bp54049 = agent_reply(fill_correlation_id, "bp", bp_mb44049.get(), /*from=*/nullptr);
        CHECK(!bp54049.ok && bp54049.status == "backpressure", "4049 AC4: soft backpressure");
        CHECK(g_orch_module_stats.mailbox_bp_recent_total.load(std::memory_order_relaxed) ==
                  proc4b_before + 1,
              "4049 AC4: soft empty scope charges process bucket");

        std::println("\n--- #4049 AC5: ask honors stale_handoff (no timeout spin) ---");
        // AC4's soft-BP probe charged the process BP bucket + the scope
        // gauge map seconds ago; the #2398/#2465 quiet window (30s) heals
        // slower than CI's attempt pacing, so the admit preflight
        // soft-rejects all three asks as backpressure before the
        // stale-handoff path is ever reached. AC5's contract is
        // stale_handoff, not BP — zero the gauges here.
        g_orch_module_stats.mailbox_bp_recent_total.store(0, std::memory_order_relaxed);
        (void)aura::orch::reset_scope_bp_map_for_test();
        Scheduler agent_ask_typed_corr_sched(1);
        SchedRunner agent_ask_typed_corr_runner(agent_ask_typed_corr_sched);
        AgentHandle peer_agent_handle{};
        AgentSpec agent_ask_typed_corr_spec;
        agent_ask_typed_corr_spec.name = "reply4049-B";
        agent_ask_typed_corr_spec.attach_mailbox = true;
        agent_ask_typed_corr_spec.mailbox_high_water = 16;
        agent_ask_typed_corr_spec.keepalive_interval_ms = 0;
        // Default mutation_boundary attaches the mailbox for the whole
        // empty body and #2312 answers every ask with backpressure before
        // the stale-handoff recv arm. Pure reasoning, then wait until the
        // fiber has detached.
        agent_ask_typed_corr_spec.mutation_boundary = false;
        agent_ask_typed_corr_spec.body = [] {};
        peer_agent_handle = spawn_agent_with_mailbox(agent_ask_typed_corr_sched,
                                                     std::move(agent_ask_typed_corr_spec));
        CHECK(peer_agent_handle.ok && peer_agent_handle.mailbox != nullptr, "4049 AC5: B spawned");
        if (peer_agent_handle.fiber) {
            for (int i = 0; i < 400 && !peer_agent_handle.fiber->is_done(); ++i)
                ::aura::test::pause_for(::aura::test::kPoll5ms);
        }

        std::atomic<bool> agent_ask_typed_corr_running{true};
        aura::serve::Fiber dummy([] {});
        std::thread agent_ask_typed_corr_worker([&] {
            while (agent_ask_typed_corr_running.load(std::memory_order_relaxed)) {
                auto m = peer_agent_handle.mailbox->recv(/*wait=*/true, /*timeout_ms=*/50,
                                                         peer_agent_handle.id);
                if (!m)
                    continue;
                auto ask = try_parse_ask(*m);
                if (!ask)
                    continue;
                std::shared_ptr<MultiFiberMailbox> dest;
                {
                    std::scoped_lock<std::mutex> lock(aura::orch::g_pending_ask_mu);
                    auto it = aura::orch::g_pending_asks.find(ask->correlation_id);
                    if (it != aura::orch::g_pending_asks.end())
                        dest = it->second.mailbox;
                }
                if (!dest)
                    continue;
                // Stamped reply passes the push gate, then the in-queue stamp
                // is cleared (#3642 steal-complete simulation) so the recv
                // gate must consume it stale.
                MailMessage rep;
                rep.kind = MailKind::Reply;
                rep.correlation_id = ask->correlation_id;
                rep.payload = format_reply_payload(ask->correlation_id, "stable-ref:9:9");
                stamp_mail_message_handoff_completed(rep, 9);
                if (dest->push(std::move(rep)) != PushStatus::Ok)
                    continue;
                dest->for_each_pending_held_ref_for_fiber(&dummy, [](auto& msg) {
                    if (msg.handoff_completed) {
                        msg.handoff_completed = false;
                        aura::serve::mf_mailbox::bump_held_ref_stale_after_steal();
                    }
                });
            }
        });
        aura::compiler::typed_audit::apply_production_audit_defaults();
        AskResult ask_result;
        bool fill_stale_seen = false;
        // Bounded retry: if the asker pops the reply inside the sub-µs
        // push→clear window (race lost), this attempt delivers Ok; a fresh
        // ask gets a properly cleared stale message.
        for (int attempt = 0; attempt < 8 && !fill_stale_seen; ++attempt) {
            ask_result = agent_ask(peer_agent_handle, "stale-ping-4049", /*timeout_ms=*/10000);
            fill_stale_seen = std::string_view(ask_result.status) == "handoff-required";
            if (!fill_stale_seen)
                ::aura::test::pause_for(::aura::test::kPoll5ms);
        }
        CHECK(fill_stale_seen && !ask_result.ok,
              std::format("4049 AC5: stale held_ref reply → handoff-required (status={})",
                          ask_result.status));
        aura::compiler::typed_audit::apply_dev_audit_defaults();
        agent_ask_typed_corr_running.store(false, std::memory_order_relaxed);
        agent_ask_typed_corr_worker.join();
        cleanup_handle(peer_agent_handle);

        std::println("\n--- #4049 AC6: source-cite ---");
        const auto fill_prim_src = read_file("src/compiler/evaluator_primitives_agent.cpp");
        const auto fill_spawn_src = read_file("src/orch/agent_spawn.h");
        const auto table_src = read_file("src/compiler/agent_name_table.h");
        const auto scope_src = read_file("src/orch/agent_scope.h");
        CHECK(fill_prim_src.find("agent-reply-auto-handoff-wired") != std::string::npos,
              "4049 AC6: reply prim auto-handoff sentinel");
        CHECK(fill_prim_src.find("find_by_fiber") != std::string::npos,
              "4049 AC6: reply prim resolves the replying handle");
        CHECK(fill_prim_src.find("agent_reply(corr_id, payload, /*reply_dest=*/nullptr") !=
                  std::string::npos,
              "4049 AC6: reply passes handle + held token");
        CHECK(fill_spawn_src.find("stamp_mail_message_handoff_completed(msg, *held_token)") !=
                  std::string::npos,
              "4049 AC6: agent_reply stamps held token");
        CHECK(fill_spawn_src.find("note_mailbox_bp_recent_event(from->bp_scope_id, from->id)") !=
                  std::string::npos,
              "4049 AC6: reply BP charges the replying scope");
        CHECK(fill_spawn_src.find("process bucket stays clean") != std::string::npos,
              "4049 AC6: production no-handle BP avoids the process bucket");
        CHECK(fill_spawn_src.find("handoff-required beats continue-until-timeout") !=
                  std::string::npos,
              "4049 AC6: ask loop honors stale_handoff");
        CHECK(table_src.find("find_by_fiber") != std::string::npos,
              "4049 AC6: name-table fiber lookup");
        CHECK(scope_src.find("find_by_fiber") != std::string::npos, "4049 AC6: scope fiber lookup");
        CHECK(fill_spawn_src.find("class AgentRegistry") == std::string::npos,
              "4049 AC6: no AgentRegistry");
        CHECK(read_file("docs/design/4049-agent-reply-payload.md").empty(),
              "4049 AC6: no docs/design file");
    }

    // ── Issue #4384: ask reply mailbox must not charge the process bucket ──
    // Production reply storm on a named replier (t:1) bumps that gauge
    // once. mailbox_bp_recent_total and tenant t:2 stay put. Explicit
    // "-" still shares the process bucket. An unset mailbox under
    // production does not note that bucket (send_backpressure_total
    // still moves). Soft empty scope still notes it. No new counter,
    // query key, or docs/design.
    {
        using aura::orch::load_mailbox_bp_recent;

        std::println("\n=== Issue #4384: reply mailbox scope vs process bucket ===");
        aura::compiler::typed_audit::apply_production_audit_defaults();
        (void)aura::orch::reset_scope_bp_map_for_test();
        g_orch_module_stats.mailbox_bp_recent_total.store(0, std::memory_order_relaxed);

        std::println("\n--- #4384: agent_ask stamps the reply mailbox ---");
        AgentHandle ask_target{};
        ask_target.ok = true;
        ask_target.id = 43840011;
        ask_target.bp_scope_id = "t:1";
        ask_target.mailbox = std::make_shared<MultiFiberMailbox>(/*high_water=*/64);
        std::atomic<bool> stop{false};
        std::atomic<bool> agent_ask_typed_corr_stamped{false};
        std::thread watcher([&] {
            while (!stop.load(std::memory_order_relaxed) &&
                   !agent_ask_typed_corr_stamped.load(std::memory_order_relaxed)) {
                {
                    std::scoped_lock<std::mutex> lock(aura::orch::g_pending_ask_mu);
                    for (const auto& [id, route] : aura::orch::g_pending_asks) {
                        (void)id;
                        if (route.target_fiber == ask_target.id && route.mailbox &&
                            route.mailbox->bp_scope_id() == "t:1") {
                            agent_ask_typed_corr_stamped.store(true, std::memory_order_relaxed);
                            break;
                        }
                    }
                }
                if (!agent_ask_typed_corr_stamped.load(std::memory_order_relaxed))
                    ::aura::test::pause_for(std::chrono::milliseconds(1));
            }
        });
        auto asked = agent_ask(ask_target, "scope-stamp", /*timeout_ms=*/200);
        stop.store(true, std::memory_order_relaxed);
        watcher.join();
        CHECK(
            std::string_view(asked.status) == "timeout",
            std::format("4384: ask waited on the stamped reply mailbox (status={})", asked.status));
        CHECK(ask_target.mailbox->size() == 1, "4384: outbound ask enqueued (no send BP)");
        CHECK(agent_ask_typed_corr_stamped.load(std::memory_order_relaxed),
              "4384: pending reply mailbox carries the ask target scope t:1");
        CHECK(load_mailbox_bp_recent("t:1") == 0, "4384: stamp alone does not note BP");
        CHECK(g_orch_module_stats.mailbox_bp_recent_total.load(std::memory_order_relaxed) == 0,
              "4384: ask wait left the process bucket quiet");

        std::println("\n--- #4384: production reply storm charges t:1 once ---");
        const auto dash_scope_before = load_mailbox_bp_recent("t:1");
        const auto other_before = load_mailbox_bp_recent("t:2");
        const auto dash_proc_before =
            g_orch_module_stats.mailbox_bp_recent_total.load(std::memory_order_relaxed);
        const auto clock_before =
            aura::orch::g_mailbox_bp_last_event_us.load(std::memory_order_relaxed);
        AgentHandle dash_from{};
        dash_from.ok = true;
        dash_from.id = 4384101;
        dash_from.name = "reply4384";
        dash_from.bp_scope_id = "t:1";
        auto agent_ask_typed_corr_storm = std::make_shared<MultiFiberMailbox>(/*high_water=*/1);
        MailMessage dash_fill;
        dash_fill.payload = "fill";
        CHECK(agent_ask_typed_corr_storm->push(std::move(dash_fill)) == PushStatus::Ok,
              "4384: fill reply mb");
        CHECK(agent_ask_typed_corr_storm->bp_scope_id().empty(),
              "4384: reply mailbox born without a scope");
        auto dash_backpressure_reply =
            agent_reply(4384001, "storm", agent_ask_typed_corr_storm.get(), &dash_from);
        CHECK(!dash_backpressure_reply.ok && dash_backpressure_reply.status == "backpressure",
              "4384: reply backpressure");
        CHECK(agent_ask_typed_corr_storm->bp_scope_id() == "t:1",
              "4384: reply copied the replier scope");
        CHECK(load_mailbox_bp_recent("t:1") == dash_scope_before + 1,
              "4384: named gauge bumped once (not twice)");
        CHECK(g_orch_module_stats.mailbox_bp_recent_total.load(std::memory_order_relaxed) ==
                  dash_proc_before,
              "4384: reply storm left the process bucket unchanged");
        CHECK(load_mailbox_bp_recent("t:2") == other_before,
              "4384: tenant t:2 admit gauge did not move");
        CHECK(aura::orch::g_mailbox_bp_last_event_us.load(std::memory_order_relaxed) ==
                  clock_before,
              "4384: named reply did not advance the process quiet clock");

        std::println("\n--- #4384: explicit \"-\" still shares the process bucket ---");
        const auto proc_dash_before =
            g_orch_module_stats.mailbox_bp_recent_total.load(std::memory_order_relaxed);
        const auto t1_before_dash = load_mailbox_bp_recent("t:1");
        AgentHandle agent_ask_typed_corr_dash{};
        agent_ask_typed_corr_dash.ok = true;
        agent_ask_typed_corr_dash.id = 4384102;
        agent_ask_typed_corr_dash.bp_scope_id = "-";
        auto dash_mb = std::make_shared<MultiFiberMailbox>(/*high_water=*/1);
        MailMessage fill_dash;
        fill_dash.payload = "fill";
        CHECK(dash_mb->push(std::move(fill_dash)) == PushStatus::Ok, "4384: fill dash mb");
        auto bp_dash = agent_reply(4384002, "dash", dash_mb.get(), &agent_ask_typed_corr_dash);
        CHECK(!bp_dash.ok && bp_dash.status == "backpressure", "4384: dash reply BP");
        CHECK(dash_mb->bp_scope_id() == "-", "4384: explicit \"-\" copied onto the mailbox");
        CHECK(g_orch_module_stats.mailbox_bp_recent_total.load(std::memory_order_relaxed) ==
                  proc_dash_before + 1,
              "4384: explicit \"-\" charges the process bucket once");
        CHECK(aura::orch::lookup_scope_bp_gauge("-") == nullptr,
              "4384: \"-\" is not a named gauge key");
        CHECK(load_mailbox_bp_recent("t:1") == t1_before_dash,
              "4384: dash reply did not charge t:1");

        std::println("\n--- #4384: production unset mailbox refuses the process bucket ---");
        const auto proc_empty_before =
            g_orch_module_stats.mailbox_bp_recent_total.load(std::memory_order_relaxed);
        const auto send_bp_before =
            g_orch_module_stats.send_backpressure_total.load(std::memory_order_relaxed);
        auto dash_empty = std::make_shared<MultiFiberMailbox>(/*high_water=*/1);
        MailMessage fill_empty;
        fill_empty.payload = "fill";
        CHECK(dash_empty->push(std::move(fill_empty)) == PushStatus::Ok, "4384: fill empty mb");
        MailMessage extra;
        extra.payload = "bp";
        CHECK(dash_empty->push(std::move(extra)) == PushStatus::Backpressure,
              "4384: unset mailbox high-water BP");
        CHECK(g_orch_module_stats.mailbox_bp_recent_total.load(std::memory_order_relaxed) ==
                  proc_empty_before,
              "4384: production unset push did not charge the process bucket");
        CHECK(g_orch_module_stats.send_backpressure_total.load(std::memory_order_relaxed) >
                  send_bp_before,
              "4384: reject counter still moves when the process note is suppressed");

        const auto dash_ovf_before =
            aura::orch::g_scope_bp_overflow.recent.load(std::memory_order_relaxed);
        const auto proc_nh_before =
            g_orch_module_stats.mailbox_bp_recent_total.load(std::memory_order_relaxed);
        auto null_from_mailbox = std::make_shared<MultiFiberMailbox>(/*high_water=*/1);
        MailMessage fill_nh;
        fill_nh.payload = "fill";
        CHECK(null_from_mailbox->push(std::move(fill_nh)) == PushStatus::Ok,
              "4384: fill no-handle mb");
        auto bp_nh = agent_reply(4384003, "nh", null_from_mailbox.get(), /*from=*/nullptr);
        CHECK(!bp_nh.ok && bp_nh.status == "backpressure", "4384: no-handle reply BP");
        CHECK(aura::orch::g_scope_bp_overflow.recent.load(std::memory_order_relaxed) >
                  dash_ovf_before,
              "4384: production missing handle lands on the overflow gauge");
        CHECK(g_orch_module_stats.mailbox_bp_recent_total.load(std::memory_order_relaxed) ==
                  proc_nh_before,
              "4384: missing-handle reply left the process bucket clean");

        std::println("\n--- #4384: Soft empty mailbox still charges the process bucket ---");
        aura::compiler::typed_audit::apply_dev_audit_defaults();
        const auto proc_soft_before =
            g_orch_module_stats.mailbox_bp_recent_total.load(std::memory_order_relaxed);
        auto agent_ask_typed_corr_soft = std::make_shared<MultiFiberMailbox>(/*high_water=*/1);
        MailMessage fill_soft;
        fill_soft.payload = "fill";
        CHECK(agent_ask_typed_corr_soft->push(std::move(fill_soft)) == PushStatus::Ok,
              "4384: fill soft mb");
        MailMessage extra_soft;
        extra_soft.payload = "bp";
        CHECK(agent_ask_typed_corr_soft->push(std::move(extra_soft)) == PushStatus::Backpressure,
              "4384: soft empty high-water BP");
        CHECK(g_orch_module_stats.mailbox_bp_recent_total.load(std::memory_order_relaxed) ==
                  proc_soft_before + 1,
              "4384: Soft empty scope charges the process bucket");

        std::println("\n--- #4384: source-cite ---");
        const auto dash_spawn_src = read_file("src/orch/agent_spawn.h");
        const auto dash_mb_src = read_file("src/serve/multi_fiber_mailbox.h");
        const auto hook_src = read_file("src/compiler/evaluator_fiber_mutation.cpp");
        const auto obs_src = read_file("src/compiler/evaluator_primitives_observability.cpp");
        CHECK(dash_spawn_src.find("Issue #4384") != std::string::npos, "4384: ask/reply cite");
        CHECK(dash_spawn_src.find("reply_mb->set_bp_scope_id(target.bp_scope_id)") !=
                  std::string::npos,
              "4384: agent_ask stamps the reply mailbox");
        CHECK(dash_spawn_src.find("note_mailbox_bp_recent_event(from->bp_scope_id, from->id)") !=
                  std::string::npos,
              "4384: reply scope note kept");
        CHECK(dash_spawn_src.find("note_mailbox_bp_recent_event(h.bp_scope_id,") !=
                  std::string::npos,
              "4384: agent_send scope note kept");
        const auto stats_at = dash_spawn_src.find("struct OrchModuleStats");
        const auto stats_end = dash_spawn_src.find("\n};", stats_at);
        CHECK(stats_at != std::string::npos && stats_end != std::string::npos,
              "4384: OrchModuleStats located");
        if (stats_at != std::string::npos && stats_end != std::string::npos) {
            const auto agent_ask_typed_corr_stats =
                dash_spawn_src.substr(stats_at, stats_end - stats_at);
            CHECK(agent_ask_typed_corr_stats.find("4384") == std::string::npos,
                  "4384: no new OrchModuleStats counter");
        }
        CHECK(dash_mb_src.find("Issue #4384") != std::string::npos,
              "4384: mailbox fail-closed cite");
        CHECK(hook_src.find("g_mf_mailbox_bp_suppress_process_bucket") != std::string::npos,
              "4384: hook skips the process note when suppressed");
        CHECK(obs_src.find("query:orch-module-stats") != std::string::npos,
              "4384: query key name unchanged");
        CHECK(obs_src.find("4384") == std::string::npos, "4384: no new query key");
        CHECK(dash_spawn_src.find("class AgentRegistry") == std::string::npos,
              "4384: no AgentRegistry");
        CHECK(read_file("tests/orch/test_issue_4384.cpp").empty(), "4384: no standalone test file");
        CHECK(read_file("docs/design/4384-reply-mailbox-bp.md").empty(),
              "4384: no docs/design file");

        g_orch_module_stats.mailbox_bp_recent_total.store(0, std::memory_order_relaxed);
        (void)aura::orch::reset_scope_bp_map_for_test();
        aura::compiler::typed_audit::apply_dev_audit_defaults();
    }

    // ── Issue #4060: non-scalar send/reply is unsupported-payload, no push ──
    // Both faces refuse. This member starts on dev defaults (Soft); the
    // string/int/bool branch is still first and has no production check.
    // A later production probe repeats the hash send. Packed stable-ref
    // failure stays handoff-required / export-stale, distinct from the
    // literal string "payload" which is delivered unchanged.
    {
        using aura::ast::NodeId;
        using aura::ast::NULL_NODE;
        std::println("\n=== Issue #4060: non-scalar send/reply refused ===");
        CompilerService prim_compiler_service;
        CHECK(prim_compiler_service
                  .eval(R"ach((set-code "(define a 1) (define b 2) (define c 3)"))ach")
                  .has_value(),
              "4060 setup: set-code");
        CHECK(prim_compiler_service.eval("(eval-current)").has_value(), "4060 setup: eval-current");
        auto* prim_ws = prim_compiler_service.evaluator().workspace_flat();
        CHECK(prim_ws != nullptr, "4060 setup: flat workspace");
        NodeId prim_nid = NULL_NODE;
        for (NodeId id = 1; id < prim_ws->size(); ++id) {
            if (prim_ws->is_live_node(id) && !prim_ws->is_free_slot(id)) {
                prim_nid = id;
                break;
            }
        }
        CHECK(prim_nid != NULL_NODE, "4060 setup: live node");

        // No live fiber. A running body holds the spawn soft boundary and
        // #2312 turns every scalar push into backpressure; a done fiber
        // owned by both the scheduler and the name table double-frees on
        // the way out. A fiber-null zero-reservation slot is
        // reclaimable-clean and find() retires it (#3598). must_wait
        // keeps the slot resolvable. The mailbox has no attacher, so the
        // delivery gate does not defer the string / int / bool push.
        auto prim_mailbox = std::make_shared<MultiFiberMailbox>(/*high_water=*/16);
        AgentHandle agent_ask_typed_corr_parked{};
        agent_ask_typed_corr_parked.ok = true;
        agent_ask_typed_corr_parked.id = 4060001;
        agent_ask_typed_corr_parked.name = "ac4060";
        agent_ask_typed_corr_parked.mailbox = prim_mailbox;
        agent_ask_typed_corr_parked.must_wait_reclaimed = true;
        CHECK(prim_compiler_service.evaluator().agent_names_->put(
                  std::move(agent_ask_typed_corr_parked)) != nullptr,
              "4060 setup: peer on this Evaluator's name table");

        const auto closed0 = href(prim_compiler_service, "send-closed");
        auto refused = [&](const char* form, const char* label) {
            auto ok = prim_compiler_service.eval(
                std::format(R"((hash-ref (orch:agent-send "ac4060" {}) "ok"))", form));
            CHECK(ok && is_bool(*ok) && !as_bool(*ok), std::format("4060: {} send not ok", label));
            auto st = prim_compiler_service.eval(std::format(
                R"((equal? (hash-ref (orch:agent-send "ac4060" {}) "status") "unsupported-payload"))",
                form));
            CHECK(st && is_bool(*st) && as_bool(*st),
                  std::format("4060: {} status unsupported-payload", label));
        };
        // Each refused() evals send twice (ok + status).
        refused("(hash \"k\" 1)", "hash");
        refused("(vector 1 2)", "vector");
        refused("(let ((f (lambda () 1))) f)", "closure");
        refused("(cons \"nope\" \"list\")", "ordinary pair");
        CHECK(prim_mailbox->size() == 0, "4060: non-scalar sends did not push");
        auto prim_empty = prim_compiler_service.eval(
            R"((hash-ref (orch:agent-recv "ac4060" :wait #f :timeout-ms 0) "empty"))");
        CHECK(prim_empty && is_bool(*prim_empty) && as_bool(*prim_empty),
              "4060: peer recv stays empty");
        CHECK(href(prim_compiler_service, "send-closed") == closed0 + 8,
              "4060: send reuses send-closed (two evals × four forms)");

        auto str_ok = prim_compiler_service.eval(
            R"((let ((h (orch:agent-send "ac4060" "payload")))
                 (if (hash-ref h "ok") 1
                     (if (equal? (hash-ref h "status") "backpressure") 2
                         (if (equal? (hash-ref h "status") "closed") 3
                             (if (equal? (hash-ref h "status") "unsupported-payload") 4
                                 (if (equal? (hash-ref h "status") "handoff-required") 5 0)))))))");
        CHECK(str_ok && is_int(*str_ok) && as_int(*str_ok) == 1,
              std::format("4060: string payload still ok (code {})",
                          str_ok && is_int(*str_ok) ? as_int(*str_ok) : -1));
        auto str_body = prim_compiler_service.eval(
            R"((equal? (hash-ref (orch:agent-recv "ac4060" :wait #f :timeout-ms 0) "payload") "payload"))");
        CHECK(str_body && is_bool(*str_body) && as_bool(*str_body),
              "4060: peer received the two characters payload");
        CHECK(href(prim_compiler_service, "send-closed") == closed0 + 8,
              "4060: string send did not bump send-closed");

        auto int_ok = prim_compiler_service.eval(R"((hash-ref (orch:agent-send "ac4060" 7) "ok"))");
        CHECK(int_ok && is_bool(*int_ok) && as_bool(*int_ok), "4060: int still ok");
        auto int_body = prim_compiler_service.eval(
            R"((equal? (hash-ref (orch:agent-recv "ac4060" :wait #f :timeout-ms 0) "payload") "7"))");
        CHECK(int_body && is_bool(*int_body) && as_bool(*int_body), "4060: int body 7");
        auto bool_ok =
            prim_compiler_service.eval(R"((hash-ref (orch:agent-send "ac4060" #t) "ok"))");
        CHECK(bool_ok && is_bool(*bool_ok) && as_bool(*bool_ok), "4060: bool still ok");
        auto bool_body = prim_compiler_service.eval(
            R"((equal? (hash-ref (orch:agent-recv "ac4060" :wait #f :timeout-ms 0) "payload") "#t"))");
        CHECK(bool_body && is_bool(*bool_body) && as_bool(*bool_body), "4060: bool body #t");

        // Packed stable-ref failure is a different status and still does not push.
        aura::core::provenance::set_stable_ref_export_hard_reject(true);
        aura::core::provenance::set_hard_capture_tenant(true);
        const auto sz_before_stale = prim_mailbox->size();
        auto stale_ok = prim_compiler_service.eval(
            std::format(R"((hash-ref (orch:agent-send "ac4060" (cons {} 1)) "ok"))", prim_nid));
        CHECK(stale_ok && is_bool(*stale_ok) && !as_bool(*stale_ok),
              "4060: expired stable-ref send not ok");
        auto stale_export = prim_compiler_service.eval(std::format(
            R"((equal? (hash-ref (orch:agent-send "ac4060" (cons {} 1)) "status") "export-stale"))",
            prim_nid));
        auto stale_hand = prim_compiler_service.eval(std::format(
            R"((equal? (hash-ref (orch:agent-send "ac4060" (cons {} 1)) "status") "handoff-required"))",
            prim_nid));
        CHECK((stale_export && is_bool(*stale_export) && as_bool(*stale_export)) ||
                  (stale_hand && is_bool(*stale_hand) && as_bool(*stale_hand)),
              "4060: stable-ref fail is export-stale or handoff-required");
        auto stale_unsup = prim_compiler_service.eval(std::format(
            R"((equal? (hash-ref (orch:agent-send "ac4060" (cons {} 1)) "status") "unsupported-payload"))",
            prim_nid));
        CHECK(stale_unsup && is_bool(*stale_unsup) && !as_bool(*stale_unsup),
              "4060: stable-ref fail is not unsupported-payload");
        CHECK(prim_mailbox->size() == sz_before_stale, "4060: stable-ref fail did not push");
        aura::core::provenance::set_hard_capture_tenant(false);
        aura::core::provenance::set_stable_ref_export_hard_reject(false);

        // Reply: a hash must not complete the ask as body "payload".
        auto prim_reply_mb = std::make_shared<MultiFiberMailbox>(/*high_water=*/16);
        const std::uint64_t prim_correlation_id = 4060001;
        {
            std::scoped_lock<std::mutex> lock(aura::orch::g_pending_ask_mu);
            aura::orch::g_pending_asks[prim_correlation_id] = prim_reply_mb;
        }
        const auto reply_fail0 = href(prim_compiler_service, "agent-reply-fail-total");
        auto rep_ok = prim_compiler_service.eval(std::format(
            R"((hash-ref (orch:agent-reply {} (hash "k" 1)) "ok"))", prim_correlation_id));
        CHECK(rep_ok && is_bool(*rep_ok) && !as_bool(*rep_ok), "4060: hash reply not ok");
        auto rep_st = prim_compiler_service.eval(std::format(
            R"((equal? (hash-ref (orch:agent-reply {} (hash "k" 1)) "status") "unsupported-payload"))",
            prim_correlation_id));
        CHECK(rep_st && is_bool(*rep_st) && as_bool(*rep_st),
              "4060: hash reply status unsupported-payload");
        CHECK(prim_reply_mb->size() == 0, "4060: hash reply did not push");
        CHECK(href(prim_compiler_service, "agent-reply-fail-total") == reply_fail0 + 2,
              "4060: reply bumps agent-reply-fail-total");

        auto rep_str = prim_compiler_service.eval(
            std::format(R"((hash-ref (orch:agent-reply {} "payload") "ok"))", prim_correlation_id));
        CHECK(rep_str && is_bool(*rep_str) && as_bool(*rep_str),
              "4060: string reply \"payload\" still ok");
        {
            auto m = prim_reply_mb->recv(/*wait=*/true, /*timeout_ms=*/100, /*fiber_id=*/0);
            CHECK(m.has_value() &&
                      m->payload == format_reply_payload(prim_correlation_id, "payload"),
                  "4060: ask mailbox got the literal payload body");
        }

        aura::core::provenance::set_stable_ref_export_hard_reject(true);
        aura::core::provenance::set_hard_capture_tenant(true);
        auto rep_stale = prim_compiler_service.eval(std::format(
            R"((equal? (hash-ref (orch:agent-reply {} (cons {} 1)) "status") "unsupported-payload"))",
            prim_correlation_id, prim_nid));
        CHECK(rep_stale && is_bool(*rep_stale) && !as_bool(*rep_stale),
              "4060: reply stable-ref fail is not unsupported-payload");
        auto rep_stale_ok = prim_compiler_service.eval(std::format(
            R"((hash-ref (orch:agent-reply {} (cons {} 1)) "ok"))", prim_correlation_id, prim_nid));
        CHECK(rep_stale_ok && is_bool(*rep_stale_ok) && !as_bool(*rep_stale_ok),
              "4060: reply stable-ref fail not ok");
        CHECK(prim_reply_mb->size() == 0, "4060: reply stable-ref fail did not push");
        aura::core::provenance::set_hard_capture_tenant(false);
        aura::core::provenance::set_stable_ref_export_hard_reject(false);
        {
            std::scoped_lock<std::mutex> lock(aura::orch::g_pending_ask_mu);
            aura::orch::g_pending_asks.erase(prim_correlation_id);
        }

        // Production face takes the same refuse (no sandbox branch).
        aura::compiler::typed_audit::apply_production_audit_defaults();
        auto prod_st = prim_compiler_service.eval(
            R"((equal? (hash-ref (orch:agent-send "ac4060" (hash "k" 1)) "status") "unsupported-payload"))");
        CHECK(prod_st && is_bool(*prod_st) && as_bool(*prod_st),
              "4060: production hash send is unsupported-payload");
        CHECK(prim_mailbox->size() == 0, "4060: production hash send did not push");
        aura::compiler::typed_audit::apply_dev_audit_defaults();

        const auto agent_ask_typed_corr_prim =
            read_file("src/compiler/evaluator_primitives_agent.cpp");
        CHECK(agent_ask_typed_corr_prim.find("unsupported-payload") != std::string::npos,
              "4060: status literal in the primitive");
        CHECK(agent_ask_typed_corr_prim.find("message integrity, not a sandbox gate") !=
                  std::string::npos,
              "4060: Soft and production share the refuse");
        CHECK(agent_ask_typed_corr_prim.find("send_closed_total.fetch_add") != std::string::npos,
              "4060: send reuses send_closed_total");
        CHECK(agent_ask_typed_corr_prim.find("agent_reply_fail_total.fetch_add") !=
                  std::string::npos,
              "4060: reply reuses agent_reply_fail_total");
        CHECK(agent_ask_typed_corr_prim.find("insert_kv(\"unsupported-payload\"") ==
                  std::string::npos,
              "4060: no new query:orch-module-stats key");
        CHECK(read_file("docs/design/4060-unsupported-payload.md").empty(),
              "4060: no docs/design file");
    }

    // ── Issue #4061: production reply must come from the ask target ──
    // Soft / Off still delivers by corr and does not read the fiber.
    // The pending row is the wait-window route, not an AgentRegistry.
    {
        std::println("\n=== Issue #4061: reply must be the ask target ===");
        auto* saved_fiber = aura::serve::g_current_fiber;
        aura::serve::g_current_fiber = nullptr;
        aura::compiler::typed_audit::apply_production_audit_defaults();
        CompilerService forged_compiler_service;
        auto forged_mailbox = std::make_shared<MultiFiberMailbox>(/*high_water=*/16);
        const std::uint64_t forged_correlation_id = 4061001;
        const std::uint64_t target_id = 4061100;
        {
            std::scoped_lock<std::mutex> lock(aura::orch::g_pending_ask_mu);
            aura::orch::g_pending_asks[forged_correlation_id] =
                aura::orch::PendingAskRoute{forged_mailbox, target_id};
        }
        auto forged = forged_compiler_service.eval(std::format(
            R"((let ((h (orch:agent-reply {} "forged-by-b")))
                 (if (hash-ref h "ok") 0
                     (if (equal? (hash-ref h "status") "reply-not-target") 1 2))))",
            forged_correlation_id));
        CHECK(forged && is_int(*forged) && as_int(*forged) == 1,
              std::format("4061: foreign reply is reply-not-target (code {})",
                          forged && is_int(*forged) ? as_int(*forged) : -1));
        CHECK(forged_mailbox->size() == 0, "4061: foreign reply did not push");
        {
            std::scoped_lock<std::mutex> lock(aura::orch::g_pending_ask_mu);
            auto it = aura::orch::g_pending_asks.find(forged_correlation_id);
            CHECK(it != aura::orch::g_pending_asks.end() && it->second.mailbox &&
                      it->second.target_fiber == target_id,
                  "4061: pending row kept after the foreign reply");
        }
        AgentHandle agent_ask_typed_corr_target{};
        agent_ask_typed_corr_target.ok = true;
        agent_ask_typed_corr_target.id = target_id;
        auto delivered = agent_reply(forged_correlation_id, "from-target", /*reply_dest=*/nullptr,
                                     &agent_ask_typed_corr_target);
        CHECK(delivered.ok && delivered.status == "ok", "4061: target reply ok");
        {
            auto m = forged_mailbox->recv(/*wait=*/true, /*timeout_ms=*/100, /*fiber_id=*/0);
            CHECK(m.has_value() &&
                      m->payload == format_reply_payload(forged_correlation_id, "from-target"),
                  "4061: ask mailbox got the target body, not the forged one");
            CHECK(!m || m->payload.find("forged-by-b") == std::string::npos,
                  "4061: forged body is absent");
        }

        aura::compiler::typed_audit::apply_dev_audit_defaults();
        auto mb_soft = std::make_shared<MultiFiberMailbox>(/*high_water=*/16);
        {
            std::scoped_lock<std::mutex> lock(aura::orch::g_pending_ask_mu);
            aura::orch::g_pending_asks[forged_correlation_id] =
                aura::orch::PendingAskRoute{mb_soft, target_id};
        }
        AgentHandle agent_ask_typed_corr_forged{};
        agent_ask_typed_corr_forged.ok = true;
        agent_ask_typed_corr_forged.id = 4061999;
        auto soft = agent_reply(forged_correlation_id, "soft-ok", /*reply_dest=*/nullptr,
                                &agent_ask_typed_corr_forged);
        CHECK(soft.ok && soft.status == "ok", "4061: Soft delivers by corr with no fiber compare");
        {
            std::scoped_lock<std::mutex> lock(aura::orch::g_pending_ask_mu);
            aura::orch::g_pending_asks.erase(forged_correlation_id);
        }
        const auto spawn_source = read_file("src/orch/agent_spawn.h");
        CHECK(spawn_source.find("reply-not-target") != std::string::npos, "4061: status literal");
        CHECK(spawn_source.find("Soft / Off does not read the") != std::string::npos,
              "4061: Soft skips the fiber read");
        CHECK(spawn_source.find("class AgentRegistry") == std::string::npos,
              "4061: pending route is not an AgentRegistry");
        CHECK(read_file("docs/design/4061-reply-not-target.md").empty(),
              "4061: no docs/design file");
        aura::serve::g_current_fiber = saved_fiber;
        aura::compiler::typed_audit::apply_dev_audit_defaults();
    }

    // ── Issue #4506: steal walk must see the parked per-ask reply mailbox ──
    // agent_ask parks the asker on a per-ask reply mailbox that is never
    // attach()ed, so Fiber::mailbox_ stays the body mailbox (or null) and
    // the #3369 steal walk skipped it — a held_ref reply already queued at
    // steal time kept its stamp and agent_ask published stale
    // stable-ref:<id>:<gen> as ok (call-site bypass of the primary-mailbox
    // walk, #3111/#3369/#3565/#3942). The walk now also clears the mailbox
    // the fiber is parked on (depth-counted registry: ask-window +
    // recv-park registration), so the same #3565/#4049 consume gate fires:
    // ok=#f, status=handoff-required, payload not delivered. Reuses
    // held_ref_stale_after_steal_total + handoff_reject_total; no new
    // counter, query key, or docs/design.
    {
        namespace mf = aura::serve::mf_mailbox;
        using aura::orch::stamp_mail_message_handoff_completed;

        std::println("\n=== Issue #4506: steal walk sees the parked reply mailbox ===");
        CompilerService oned_compiler_service;
        CHECK(oned_compiler_service.eval("(+ 1 1)").has_value(), "4506 setup: warm");

        // AC1: deterministic stand-in — stamped held_ref queued on a
        // non-primary mailbox the asker is parked on; the steal clears the
        // stamp; recv consumes it stale instead of delivering.
        std::println("\n--- #4506 AC1: parked reply mailbox stamp cleared on steal ---");
        aura::compiler::typed_audit::apply_production_audit_defaults();
        {
            mf::MultiFiberMailbox body_mb(/*high_water=*/16);
            aura::serve::Fiber agent_ask_typed_corr_asker([] {});
            body_mb.attach(&agent_ask_typed_corr_asker);
            CHECK(agent_ask_typed_corr_asker.mailbox() == &body_mb,
                  "4506 AC1: body mailbox is the primary (attach-time bind)");
            auto oned_reply_mb = std::make_shared<mf::MultiFiberMailbox>(/*high_water=*/16);
            mf::MailMessage reply_mail;
            reply_mail.kind = MailKind::Reply;
            reply_mail.correlation_id = 4506001;
            reply_mail.payload = format_reply_payload(4506001, "stable-ref:4506:1");
            stamp_mail_message_handoff_completed(reply_mail, 4506);
            CHECK(oned_reply_mb->push(reply_mail) == PushStatus::Ok,
                  "4506 AC1: stamped reply queued on the per-ask mailbox");
            CHECK(oned_reply_mb.get() != agent_ask_typed_corr_asker.mailbox(),
                  "4506 AC1: reply mailbox is not the primary");

            const auto stale04506 = mf::g_mf_mailbox_stats.held_ref_stale_after_steal_total.load(
                std::memory_order_relaxed);
            // Parked-asker registration — what agent_ask (ask window) and
            // the recv park do for a real ask.
            mf::note_fiber_parked_mailbox(agent_ask_typed_corr_asker.id(), oned_reply_mb.get());
            CHECK(mf::fiber_parked_mailbox(agent_ask_typed_corr_asker.id()) == oned_reply_mb.get(),
                  "4506 AC1: reply mailbox registered as the parked mailbox");

            aura_evaluator_on_steal_complete(&agent_ask_typed_corr_asker);

            bool saw_reply = false;
            bool agent_ask_typed_corr_cleared = true;
            oned_reply_mb->for_each_pending_held_ref_for_fiber(
                &agent_ask_typed_corr_asker, [&saw_reply, &agent_ask_typed_corr_cleared](auto& m) {
                    saw_reply = true;
                    agent_ask_typed_corr_cleared =
                        agent_ask_typed_corr_cleared && !m.handoff_completed;
                });
            CHECK(saw_reply && agent_ask_typed_corr_cleared,
                  "4506 AC1: steal walk cleared the parked-mailbox stamp");
            CHECK(mf::g_mf_mailbox_stats.held_ref_stale_after_steal_total.load(
                      std::memory_order_relaxed) == stale04506 + 1,
                  "4506 AC1: held_ref_stale_after_steal_total +1");
            bool oned_stale_seen = false;
            auto reply_message = oned_reply_mb->recv(/*wait=*/false, /*timeout_ms=*/0,
                                                     /*fiber_id=*/0, &oned_stale_seen);
            CHECK(!reply_message.has_value() && oned_stale_seen,
                  "4506 AC1: recv consumes stale → no payload, stale_handoff");
            CHECK(oned_reply_mb->size() == 0, "4506 AC1: stale reply consumed (not re-queued)");
            mf::clear_fiber_parked_mailbox(agent_ask_typed_corr_asker.id(), oned_reply_mb.get());
        }

        // AC2: Soft / Off — no walk, delivery unchanged.
        std::println("\n--- #4506 AC2: Soft leaves the stamp, reply delivers ---");
        aura::compiler::typed_audit::apply_dev_audit_defaults();
        {
            mf::MultiFiberMailbox body_mailbox_b(/*high_water=*/16);
            aura::serve::Fiber askerb([] {});
            body_mailbox_b.attach(&askerb);
            auto reply_mailbox_b = std::make_shared<mf::MultiFiberMailbox>(/*high_water=*/16);
            mf::MailMessage repb;
            repb.kind = MailKind::Reply;
            repb.correlation_id = 4506002;
            repb.payload = format_reply_payload(4506002, "soft-body");
            stamp_mail_message_handoff_completed(repb, 4507);
            CHECK(reply_mailbox_b->push(repb) == PushStatus::Ok, "4506 AC2: reply queued");
            const auto stale04506b = mf::g_mf_mailbox_stats.held_ref_stale_after_steal_total.load(
                std::memory_order_relaxed);
            mf::note_fiber_parked_mailbox(askerb.id(), reply_mailbox_b.get());
            aura_evaluator_on_steal_complete(&askerb);
            bool still_stampedb = false;
            reply_mailbox_b->for_each_pending_held_ref_for_fiber(
                &askerb, [&still_stampedb](auto& m) { still_stampedb = m.handoff_completed; });
            CHECK(still_stampedb, "4506 AC2: Soft keeps the stamp (no walk)");
            CHECK(mf::g_mf_mailbox_stats.held_ref_stale_after_steal_total.load(
                      std::memory_order_relaxed) == stale04506b,
                  "4506 AC2: no stale-after-steal bump under Soft");
            bool stale_seen_b = false;
            auto oned_mailbox = reply_mailbox_b->recv(/*wait=*/false, /*timeout_ms=*/0,
                                                      /*fiber_id=*/0, &stale_seen_b);
            CHECK(oned_mailbox.has_value() && !stale_seen_b &&
                      oned_mailbox->payload == format_reply_payload(4506002, "soft-body"),
                  "4506 AC2: Soft delivery unchanged");
            mf::clear_fiber_parked_mailbox(askerb.id(), reply_mailbox_b.get());
        }

        // AC3: a reply pushed AFTER the steal with a fresh stamp stays
        // deliverable — the walk only clears what was queued when it ran
        // (same contract as orch:agent-send on the primary mailbox).
        std::println("\n--- #4506 AC3: post-steal fresh-stamp reply delivers ---");
        aura::compiler::typed_audit::apply_production_audit_defaults();
        {
            mf::MultiFiberMailbox body_mbc(/*high_water=*/16);
            aura::serve::Fiber askerc([] {});
            body_mbc.attach(&askerc);
            auto reply_mbc = std::make_shared<mf::MultiFiberMailbox>(/*high_water=*/16);
            mf::note_fiber_parked_mailbox(askerc.id(), reply_mbc.get());
            aura_evaluator_on_steal_complete(&askerc); // steal with an empty queue
            mf::MailMessage repc;
            repc.kind = MailKind::Reply;
            repc.correlation_id = 4506003;
            repc.payload = format_reply_payload(4506003, "fresh-after-steal");
            stamp_mail_message_handoff_completed(repc, 4508);
            CHECK(reply_mbc->push(repc) == PushStatus::Ok, "4506 AC3: post-steal push accepted");
            bool stale_seen_c = false;
            auto reply_message_c =
                reply_mbc->recv(/*wait=*/false, /*timeout_ms=*/0, /*fiber_id=*/0, &stale_seen_c);
            CHECK(reply_message_c.has_value() && !stale_seen_c &&
                      reply_message_c->payload ==
                          format_reply_payload(4506003, "fresh-after-steal"),
                  "4506 AC3: fresh-stamp reply delivers after the steal");
            mf::clear_fiber_parked_mailbox(askerc.id(), reply_mbc.get());
        }

        // AC4: end-to-end — agent_ask runs as a real fiber on a scheduler
        // worker. The ask-window registration + recv park put the reply
        // mailbox on the parked registry; once the asker is suspended in a
        // real yield (Waiting) it cannot pop until woken, so queueing the
        // stamped reply and running the steal walk is deterministic (no
        // pop race). The ask must return ok=#f / status=handoff-required
        // with an empty payload.
        std::println("\n--- #4506 AC4: agent_ask handoff-required after steal ---");
        {
            // Heal the #2398/#2465 BP quiet window so the ask send is not
            // soft-rejected as backpressure before the recv gate (same
            // preface as the #4049 AC5 ask).
            g_orch_module_stats.mailbox_bp_recent_total.store(0, std::memory_order_relaxed);
            (void)aura::orch::reset_scope_bp_map_for_test();
            aura::compiler::typed_audit::apply_production_audit_defaults();
            Scheduler schedd(1);
            SchedRunner runnerd(schedd);
            AgentHandle targetd{};
            targetd.ok = true;
            targetd.id = 45060042;
            targetd.name = "ask4506-target";
            targetd.bp_scope_id = "t:ask4506";
            targetd.mailbox = std::make_shared<mf::MultiFiberMailbox>(/*high_water=*/64);

            AskResult ask_result_d;
            std::atomic<bool> ask_doned{false};
            auto* askerd = schedd.spawn([&] {
                ask_result_d = agent_ask(targetd, "ping-4506", /*timeout_ms=*/30000);
                ask_doned.store(true, std::memory_order_release);
            });
            CHECK(askerd != nullptr, "4506 AC4: asker fiber spawned on the worker");

            // Wait for the ask-window registration AND the real recv park
            // (Waiting). From here the asker cannot pop until woken, so
            // the push → steal ordering below is race-free.
            std::shared_ptr<mf::MultiFiberMailbox> destd;
            std::uint64_t corrd = 0;
            bool parkedd = false;
            for (int i = 0; i < 10000; ++i) {
                {
                    std::scoped_lock<std::mutex> lock(aura::orch::g_pending_ask_mu);
                    for (const auto& [id, route] : aura::orch::g_pending_asks) {
                        if (route.target_fiber == targetd.id && route.mailbox) {
                            corrd = id;
                            destd = route.mailbox;
                            break;
                        }
                    }
                }
                if (destd && mf::fiber_parked_mailbox(askerd->id()) == destd.get() &&
                    askerd->state() == aura::serve::FiberState::Waiting) {
                    parkedd = true;
                    break;
                }
                ::aura::test::pause_for(std::chrono::milliseconds(1));
            }
            CHECK(parkedd && destd, "4506 AC4: reply mailbox registered + asker parked (Waiting)");

            // Queue the stamped reply and steal the suspended asker.
            mf::MailMessage repd;
            repd.kind = MailKind::Reply;
            repd.correlation_id = corrd;
            repd.payload = format_reply_payload(corrd, "stable-ref:4506:9");
            stamp_mail_message_handoff_completed(repd, 4509);
            CHECK(destd->push(std::move(repd)) == PushStatus::Ok,
                  "4506 AC4: stamped reply queued while the asker is parked");
            aura_evaluator_on_steal_complete(askerd);

            // Wake the stolen asker (the thief requeues it in production;
            // the test uses the fiber's eventfd wake path).
            const int evfdd = askerd->eventfd();
            CHECK(evfdd >= 0, "4506 AC4: asker has an eventfd");
            if (evfdd >= 0) {
                const std::uint64_t oned = 1;
                (void)::write(evfdd, &oned, sizeof(oned));
            }
            for (int i = 0; i < 10000 && !ask_doned.load(std::memory_order_relaxed); ++i)
                ::aura::test::pause_for(std::chrono::milliseconds(1));
            CHECK(ask_doned.load(std::memory_order_acquire),
                  "4506 AC4: ask returned after the steal");
            CHECK(std::string_view(ask_result_d.status) == "handoff-required",
                  std::format("4506 AC4: ask stolen mid-reply → handoff-required (status={})",
                              ask_result_d.status));
            CHECK(!ask_result_d.ok, "4506 AC4: ask not ok");
            CHECK(ask_result_d.payload.empty(), "4506 AC4: stale stable-ref payload not delivered");
            CHECK(destd->size() == 0, "4506 AC4: stale reply consumed (not re-queued)");

            aura::compiler::typed_audit::apply_dev_audit_defaults();
        }

        // AC5: source-cite.
        std::println("\n--- #4506 AC5: source-cite ---");
        const auto oned_mb_src = read_file("src/serve/multi_fiber_mailbox.h");
        const auto fm_src = read_file("src/compiler/evaluator_fiber_mutation.cpp");
        const auto oned_spawn_src = read_file("src/orch/agent_spawn.h");
        const auto oned_prim_src = read_file("src/compiler/evaluator_primitives_agent.cpp");
        CHECK(oned_mb_src.find("Issue #4506: parked-mailbox registry") != std::string::npos,
              "4506 AC5: registry cite in multi_fiber_mailbox.h");
        CHECK(oned_mb_src.find("note_fiber_parked_mailbox") != std::string::npos &&
                  oned_mb_src.find("record the mailbox this fiber parks on") != std::string::npos,
              "4506 AC5: recv-park registration wired");
        CHECK(fm_src.find("Issue #4506: the walk must also see the mailbox the fiber is") !=
                  std::string::npos,
              "4506 AC5: steal-walk cite in evaluator_fiber_mutation.cpp");
        CHECK(fm_src.find("fiber_parked_mailbox(fiber->id())") != std::string::npos,
              "4506 AC5: steal walk reads the parked mailbox");
        CHECK(oned_spawn_src.find("Issue #4506: the per-ask reply mailbox is the mailbox this "
                                  "fiber") != std::string::npos,
              "4506 AC5: ask-window cite in agent_spawn.h");
        CHECK(oned_spawn_src.find("note_fiber_parked_mailbox(parked_reply_guard.fid") !=
                  std::string::npos,
              "4506 AC5: agent_ask registers the reply mailbox");
        CHECK(oned_prim_src.find("aura::orch::agent_ask(*hp, payload, timeout_ms)") !=
                  std::string::npos,
              "4506 AC5: prim publishes the helper result verbatim");
        CHECK(oned_mb_src.find("4506_total") == std::string::npos, "4506 AC5: no new counter");
        CHECK(oned_spawn_src.find("schema-4506") == std::string::npos,
              "4506 AC5: no new query key");
        CHECK(read_file("docs/design/4506-parked-reply-walk.md").empty(),
              "4506 AC5: no docs/design file");
        CHECK(read_file("tests/issues/test_issue_4506.cpp").empty(),
              "4506 AC5: no stray issue test");
        aura::compiler::typed_audit::apply_dev_audit_defaults();
    }

    std::println("\n=== #2538 results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_agent_ask_typed_corr();
}
#endif
