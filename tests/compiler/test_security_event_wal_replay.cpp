// @category: unit
// @reason: Issue #2225 — durable side-car SecurityEvent WAL + expand ring
// to 1024 + wrap counter, for forensic replay after process restart.
//
//   AC1: ring ≥ 1024; ring-wrap-total increments when N>1024 denies
//   AC2: durable write when WAL forced; AURA_SANDBOX=off no spill
//   AC3: restart + enable(dir) replays records into the live ring
//        with monotonic seq; #2156 mid (epoch, not tenant) preserved
//   AC4: hot path cost — append_security_event still cheap when WAL
//        off (no syscalls); persist_security_event short-circuits
//   AC5: source-cite (ring size, WAL append, replay loop) + #2150
//        / #2156 / #2054 regression: production defaults still wire
//        mutation_audit_wal + side-car together
//
// Source-cite map (covered by AC1/AC5 + grep-able from commit):
//   src/core/security_event.hh:70-77           ring size + wrap counter
//   src/core/security_event.hh:81-110          append_security_event
//   src/core/security_event_wal.hh:140-180     WAL record format + magic
//   src/core/security_event_wal.hh:241-282     append (fwrite + flush)
//   src/core/security_event_wal.hh:191-237     enable + replay
//   src/core/security_event_wal.hh:374-405     persist_security_event
//   src/compiler/evaluator_security.cpp:303-308 effect allow/deny persist
//   src/compiler/evaluator_security.cpp:613-620 isolation-deny persist
//   src/compiler/evaluator_security.cpp:381-410 enable_security_event_wal
//   src/compiler/evaluator_security.cpp:423-424 auto-pair in
//                                                enable_mutation_audit_wal

#include "core/runtime_config.hh"
#include "test_harness.hpp"

#include "compiler/security_capabilities.h"
#include "compiler/security_defaults.hh"
#include "compiler/typed_mutation_audit.h"
#include "core/capability_model.hh"
#include "core/mutation_audit_wal.hh"
#include "core/sandbox.hh"
#include "core/security_event.hh"
#include "core/security_event_wal.hh"
#include "core/wal_append_fail_slo.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <fstream>
#include <print>
#include <string>
#include <string_view>
#include <vector>

import std;
import aura.compiler.evaluator;
import aura.compiler.service;
import aura.compiler.value;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::security::kEffectMutate;
using aura::compiler::typed_audit::apply_dev_audit_defaults;
using aura::compiler::typed_audit::apply_production_audit_defaults;
using aura::compiler::types::as_int;
using aura::compiler::types::as_string_idx;
using aura::compiler::types::is_int;
using aura::compiler::types::is_string;
using aura::core::audit_wal::AuditWalRecord;
using aura::core::audit_wal::g_mutation_audit_wal;
using aura::core::audit_wal::kAuditWalMagic;
using aura::core::audit_wal::kAuditWalRecordV1Size;
using aura::core::audit_wal::kAuditWalVersion;
using aura::core::audit_wal::make_record;
using aura::core::audit_wal::reset_audit_wal_for_test;
using aura::core::audit_wal::snapshot_audit_wal_stats;
using aura::core::capability::reset_capability_effects_for_test;
using aura::core::sandbox::SandboxMode;
using aura::core::sandbox::set_mode;
using aura::core::security_event::append_security_event;
using aura::core::security_event::g_security_event_ring;
using aura::core::security_event::kSecurityEventRingSize;
using aura::core::security_event::reset_security_event_ring_for_test;
using aura::core::security_event::SecurityEventKind;
using aura::core::security_event_wal::emit_security_event_durable;
using aura::core::security_event_wal::g_security_event_wal;
using aura::core::security_event_wal::reset_security_event_wal_for_test;
using aura::core::security_event_wal::snapshot_security_event_wal_stats;
using aura::test::g_failed;
using aura::test::g_passed;

namespace fs = std::filesystem;

std::int64_t href_posture(CompilerService& cs, std::string_view key) {
    auto r =
        cs.eval(std::format("(hash-ref (engine:metrics \"query:security-posture\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

std::int64_t href_wal_stats(CompilerService& cs, std::string_view key) {
    auto r =
        cs.eval(std::format("(hash-ref (engine:metrics \"query:audit-wal-stats\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

int count_wal_prefix(const fs::path& dir, std::string_view prefix) {
    int n = 0;
    std::error_code ec;
    if (!fs::exists(dir, ec))
        return 0;
    for (const auto& ent : fs::directory_iterator(dir, ec)) {
        const auto name = ent.path().filename().string();
        if (name.size() >= prefix.size() && name.compare(0, prefix.size(), prefix) == 0 &&
            ent.path().extension() == ".wal")
            ++n;
    }
    return n;
}

// Clean a temp WAL dir; returns the path.
fs::path fresh_wal_dir(const std::string& tag) {
    const auto base =
        fs::temp_directory_path() / (std::string("aura-sec-event-wal-") + tag + "-XXXXXX");
    fs::remove_all(base);
    fs::create_directories(base);
    return base;
}

void reset_all() {
    reset_capability_effects_for_test();
    reset_audit_wal_for_test();
    reset_security_event_wal_for_test();
    reset_security_event_ring_for_test();
    aura::core::wal_slo::reset_wal_append_fail_slo_for_test();
    apply_dev_audit_defaults();
    set_mode(SandboxMode::Off);
}

std::string read_repo_file(const char* path) {
    for (const auto& p :
         {std::string(path), std::string("../") + path, std::string("../../") + path}) {
        std::ifstream in(p);
        if (!in)
            continue;
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }
    return {};
}

std::uint64_t now_ms() noexcept {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::system_clock::now().time_since_epoch())
                                          .count());
}

std::int64_t href_evol_int(CompilerService& cs, std::uint64_t mid, std::string_view key) {
    auto r = cs.eval(std::format(
        "(hash-ref (engine:metrics \"query:evolution-audit-decision\" {}) \"{}\")", mid, key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

std::string href_evol_reason(CompilerService& cs, std::uint64_t mid) {
    auto r = cs.eval(std::format(
        "(hash-ref (engine:metrics \"query:evolution-audit-decision\" {}) \"last-se-reason\")",
        mid));
    if (!r || !is_string(*r))
        return {};
    const auto idx = as_string_idx(*r);
    const auto heap = cs.evaluator().string_heap();
    if (idx >= heap.size())
        return {};
    return std::string(heap[idx]);
}

void write_v1_audit_segment(const fs::path& dir, const std::vector<AuditWalRecord>& recs) {
    fs::create_directories(dir);
    const auto path = dir / "audit-0.wal";
    std::FILE* f = std::fopen(path.c_str(), "wb");
    CHECK(f != nullptr, "3465: open v1 audit segment");
    if (!f)
        return;
    (void)std::fwrite(kAuditWalMagic, 1, 8, f);
    const std::uint32_t ver = kAuditWalVersion;
    (void)std::fwrite(&ver, sizeof(ver), 1, f);
    for (const auto& rec : recs) {
        const auto n = std::fwrite(&rec, 1, kAuditWalRecordV1Size, f);
        CHECK(n == kAuditWalRecordV1Size, "3465: write v1 prefix");
    }
    std::fclose(f);
}

const aura::core::security_event::SecurityEvent* find_se_by_mid(std::uint64_t mid) {
    auto& ring = g_security_event_ring();
    const auto seq = ring.seq.load(std::memory_order_relaxed);
    for (std::uint64_t i = 0; i < seq && i < kSecurityEventRingSize; ++i) {
        const auto& e = ring.ring[i % kSecurityEventRingSize];
        if (e.mutation_id == mid)
            return &e;
    }
    return nullptr;
}

} // namespace

int run_test_security_event_wal_replay() {
    std::println("=== Issue #2225: security event WAL + ring expand + replay ===");
    CHECK(true, "issue stamp #2225");
    CompilerService cs;
    auto& ev = cs.evaluator();

    // ── AC1: ring ≥ 1024; wrap counter increments when N>1024 denies ──
    {
        std::println("\n--- AC1: ring size + wrap counter ---");
        reset_all();
        auto& ring = g_security_event_ring();
        CHECK(kSecurityEventRingSize == 1024, "AC1: ring size bumped to 1024");
        CHECK(static_cast<std::int64_t>(kSecurityEventRingSize) == href_posture(cs, "ring-size"),
              "AC1: ring-size surfaced via query:security-posture");
        // Inject kSecurityEventRingSize + 10 events; expect ring-wrap-total
        // to equal exactly 10 (the events past the ring size).
        for (std::uint64_t i = 0; i < kSecurityEventRingSize + 10; ++i) {
            append_security_event(ring, SecurityEventKind::EffectDeny,
                                  /*tenant=*/1, /*mutation_id=*/i + 1, /*epoch=*/7,
                                  /*effect_bits=*/kEffectMutate, "test:ac1-wrap", "wrap-test");
        }
        const auto wrap_total = ring.ring_wrap_total.load(std::memory_order_relaxed);
        std::println("  ring wrap counter after {} appends: {}", kSecurityEventRingSize + 10,
                     wrap_total);
        CHECK(wrap_total == 10, "AC1: ring-wrap-total == 10 after 1034 appends");
        CHECK(static_cast<std::int64_t>(wrap_total) == href_posture(cs, "ring-wrap-total"),
              "AC1: ring-wrap-total surfaced via query:security-posture");
    }

    // ── AC2: durable write when WAL forced; AURA_SANDBOX=off no spill ──
    {
        std::println("\n--- AC2: durable side-car under multi-tenant/Strict ---");
        reset_all();
        auto& ring = g_security_event_ring();
        const auto dir = fresh_wal_dir("ac2");
        // Enable the side-car directly via the evaluator.
        CHECK(ev.enable_security_event_wal(dir.string()),
              "AC2: enable_security_event_wal under fresh dir");
        // Inject 5 events — they should be persisted to the side-car file.
        for (std::uint64_t i = 0; i < 5; ++i) {
            append_security_event(ring, SecurityEventKind::EffectAllow,
                                  /*tenant=*/42, /*mutation_id=*/1000 + i, /*epoch=*/7,
                                  /*effect_bits=*/kEffectMutate, "test:ac2-allow", "ac2-allow",
                                  /*denied=*/false, /*fiber=*/i);
        }
        // Persist each event to the WAL (mirroring the hot-path wire-up
        // in evaluator_security.cpp:303 / 613).
        const auto ts = now_ms();
        for (std::uint64_t i = 0; i < 5; ++i) {
            CHECK(aura::core::security_event_wal::persist_security_event(
                      SecurityEventKind::EffectAllow, 42, 1000 + i, 7, kEffectMutate,
                      "test:ac2-allow", "ac2-allow", /*denied=*/false, /*fiber=*/i, ts),
                  std::format("AC2: persist_security_event #{} returned true", i));
        }
        const auto snap = snapshot_security_event_wal_stats();
        std::println("  wal persisted={} replay={} append-fail={}", snap.persisted,
                     snap.replay_count, snap.append_fail);
        CHECK(snap.persisted >= 5, "AC2: side-car persisted ≥ 5 records");
        CHECK(snap.append_fail == 0, "AC2: side-car no append failures");
        // Verify the on-disk file exists + has records.
        const auto seg_path = dir / "security-event-0.wal";
        CHECK(fs::exists(seg_path), "AC2: side-car segment file written");
        const auto sz = fs::file_size(seg_path);
        CHECK(sz > 8 + 4, "AC2: side-car file > magic+version header");
        // Cleanup.
        ev.disable_security_event_wal();
        fs::remove_all(dir);
    }

    // ── AC3: restart + enable(dir) replays records into live ring ──
    {
        std::println("\n--- AC3: restart + replay round-trip ---");
        reset_all();
        const auto dir = fresh_wal_dir("ac3");
        // Phase 1: enable + write 3 events + disable (simulates a process
        // exit that flushes the WAL but loses the in-memory ring).
        {
            auto& ring = g_security_event_ring();
            CHECK(ev.enable_security_event_wal(dir.string()), "AC3 phase1: enable side-car");
            for (std::uint64_t i = 0; i < 3; ++i) {
                append_security_event(ring, SecurityEventKind::EffectDeny, /*tenant=*/99,
                                      /*mutation_id=*/5000 + i, /*epoch=*/13, kEffectMutate,
                                      "test:ac3-restart", "ac3-restart-deny",
                                      /*denied=*/true, /*fiber=*/i + 1);
            }
            const auto ts = now_ms();
            for (std::uint64_t i = 0; i < 3; ++i) {
                (void)aura::core::security_event_wal::persist_security_event(
                    SecurityEventKind::EffectDeny, 99, 5000 + i, 13, kEffectMutate,
                    "test:ac3-restart", "ac3-restart-deny", /*denied=*/true,
                    /*fiber=*/i + 1, ts);
            }
            ev.disable_security_event_wal();
            // Simulate the in-memory ring being wiped (process restart).
            reset_security_event_ring_for_test();
        }
        // Verify post-disable state.
        const auto& ring_post_disable = g_security_event_ring();
        CHECK(ring_post_disable.seq.load(std::memory_order_relaxed) == 0,
              "AC3: ring seq reset to 0 after process restart sim");
        // Phase 2: re-enable in a new "process" — replay should restore
        // the 3 events and advance ring.seq to 3.
        {
            auto& ring = g_security_event_ring();
            CHECK(ev.enable_security_event_wal(dir.string()),
                  "AC3 phase2: re-enable side-car (replay)");
            const auto seq_after = ring.seq.load(std::memory_order_relaxed);
            const auto total_after = ring.total.load(std::memory_order_relaxed);
            std::println("  ring seq={} total={} after replay", seq_after, total_after);
            CHECK(seq_after >= 3, "AC3: ring.seq ≥ 3 after replay (monotonic)");
            CHECK(total_after >= 3, "AC3: ring.total ≥ 3 after replay");
            const auto snap = snapshot_security_event_wal_stats();
            CHECK(snap.replay_count >= 1, "AC3: side-car replay count ≥ 1");
            CHECK(snap.crash_recovery_success >= 1, "AC3: crash-recovery success ≥ 1");
            // Verify the replayed events have their original mid (epoch 13,
            // not tenant 99 — #2156 lineage).
            std::uint64_t found_b = 0;
            for (std::uint64_t s = 0; s < seq_after; ++s) {
                const auto& slot = ring.ring[s % kSecurityEventRingSize];
                if (slot.mutation_id >= 5000 && slot.mutation_id < 5003 && slot.tenant_id == 99) {
                    found_b++;
                    CHECK(slot.epoch == 13, "AC3: replayed mid epoch preserved (#2156)");
                }
            }
            CHECK(found_b == 3, "AC3: all 3 events restored (mid 5000..5002)");
        }
        ev.disable_security_event_wal();
        fs::remove_all(dir);
    }

    // ── AC4: hot path cost — no syscalls when WAL off ──
    {
        std::println("\n--- AC4: hot-path cost when WAL disabled ---");
        reset_all();
        // WAL is disabled by default; persist_security_event must short-
        // circuit with a single bool load + return false. We can only
        // verify the return value here (no syscall observation in unit
        // test). The real perf check is in soak / chaos tests.
        const auto ret = aura::core::security_event_wal::persist_security_event(
            SecurityEventKind::EffectDeny, 1, 1, 1, 0, "test:ac4-off", "off",
            /*denied=*/true, /*fiber=*/0, /*ts=*/0);
        CHECK(!ret, "AC4: persist_security_event returns false when WAL off");
        const auto snap = snapshot_security_event_wal_stats();
        CHECK(snap.persisted == 0, "AC4: no WAL persisted records when off");
        CHECK(snap.enabled == 0, "AC4: wal-enabled = 0 when off");
    }

    // ── AC5: source-cite + regression (auto-pair in enable_mutation_audit_wal) ──
    {
        std::println("\n--- AC5: source-cite + #2150 auto-pair ---");
        reset_all();
        const auto dir = fresh_wal_dir("ac5");
        // enable_mutation_audit_wal should also enable the side-car
        // (auto-pair under #2150 production defaults).
        CHECK(ev.enable_mutation_audit_wal(dir.string()), "AC5: enable_mutation_audit_wal");
        CHECK(ev.security_event_wal_enabled(), "AC5: side-car auto-enabled by #2150 auto-pair");
        CHECK(ev.mutation_audit_wal_enabled(), "AC5: mutation WAL enabled");
        CHECK(static_cast<std::int64_t>(1) == href_posture(cs, "mutation-wal-paired"),
              "AC5: mutation-wal-paired = 1 under both WALs enabled");
        CHECK(static_cast<std::int64_t>(1) == href_posture(cs, "wal-enabled"),
              "AC5: wal-enabled = 1 under both WALs enabled");
        // Source-cite — print the line numbers for grep reference.
        std::println("  src/core/security_event.hh:70-77         ring size + wrap counter");
        std::println("  src/core/security_event.hh:81-110        append_security_event");
        std::println("  src/core/security_event_wal.hh:140-180   WAL record + magic");
        std::println("  src/core/security_event_wal.hh:241-282   append (fwrite + flush)");
        std::println("  src/core/security_event_wal.hh:191-237   enable + replay");
        std::println("  src/core/security_event_wal.hh:374-405   persist_security_event");
        std::println("  src/compiler/evaluator_security.cpp:303  effect allow/deny persist");
        std::println("  src/compiler/evaluator_security.cpp:613  isolation-deny persist");
        std::println("  src/compiler/evaluator_security.cpp:381  enable_security_event_wal");
        std::println(
            "  src/compiler/evaluator_security.cpp:423  auto-pair in enable_mutation_audit_wal");
        // Cleanup.
        ev.disable_mutation_audit_wal();
        CHECK(!ev.mutation_audit_wal_enabled(),
              "AC5: disable_mutation_audit_wal turns off mutation WAL");
        CHECK(!ev.security_event_wal_enabled(),
              "AC5: disable_mutation_audit_wal also disables side-car");
        fs::remove_all(dir);
    }

    // ── Issue #3056: production WAL append_fail arms posture ──
    {
        using aura::core::wal_slo::decide_wal_append_fail_slo;
        using aura::core::wal_slo::g_wal_append_fail_slo_counters;
        using aura::core::wal_slo::kWalAppendFailSloIssue;
        using aura::core::wal_slo::WalAppendFailSloInput;

        std::println("\n--- #3056 AC1: WAL off / Soft does not arm ---");
        reset_all();
        CHECK(href_posture(cs, "wal-append-fail-slo-wired") == 1, "3056 AC1: wired");
        CHECK(href_posture(cs, "schema-wal-append-fail-slo") == kWalAppendFailSloIssue,
              "3056 AC1: schema");
        CHECK(href_posture(cs, "wal-append-fail-breach") == 0, "3056 AC1: no breach WAL-off");
        g_wal_append_fail_slo_counters.inject_fail_remaining.store(1, std::memory_order_relaxed);
        const auto off_ret = aura::core::security_event_wal::persist_security_event(
            SecurityEventKind::EffectDeny, 1, 1, 1, 0, "test:3056-off", "off", true, 0, 0);
        CHECK(!off_ret, "3056 AC1: persist short-circuits when WAL off");
        CHECK(g_wal_append_fail_slo_counters.inject_fail_remaining.load(
                  std::memory_order_relaxed) == 1,
              "3056 AC1: inject not consumed on WAL-off path");
        CHECK(snapshot_security_event_wal_stats().append_fail == 0,
              "3056 AC1: no append_fail bump when WAL off");
        CHECK(href_posture(cs, "wal-append-fail-breach") == 0,
              "3056 AC1: still no breach after off persist");

        {
            const auto dir_soft = fresh_wal_dir("3056-ac1-soft");
            CHECK(ev.enable_security_event_wal(dir_soft.string()),
                  "3056 AC1: enable SE WAL (Soft)");
            g_wal_append_fail_slo_counters.inject_fail_remaining.store(1,
                                                                       std::memory_order_relaxed);
            const auto soft_fail = aura::core::security_event_wal::persist_security_event(
                SecurityEventKind::EffectDeny, 1, 2, 1, 0, "test:3056-soft", "soft", true, 0, 0);
            CHECK(!soft_fail, "3056 AC1: Soft inject still returns false");
            CHECK(snapshot_security_event_wal_stats().append_fail >= 1,
                  "3056 AC1: Soft still bumps append-fail");
            CHECK(href_posture(cs, "wal-append-fail-breach") == 0,
                  "3056 AC1: Soft observe-only (no arm)");
            ev.disable_security_event_wal();
            fs::remove_all(dir_soft);
        }

        std::println("\n--- #3056 AC2: production + inject fail → breach ---");
        reset_all();
        apply_production_audit_defaults();
        const auto dir_ac2 = fresh_wal_dir("3056-ac2");
        CHECK(ev.enable_security_event_wal(dir_ac2.string()), "3056 AC2: enable SE WAL");
        g_wal_append_fail_slo_counters.inject_fail_remaining.store(1, std::memory_order_relaxed);
        const auto fail_ret = aura::core::security_event_wal::persist_security_event(
            SecurityEventKind::EffectDeny, 7, 77, 1, 0, "test:3056-ac2", "inject", true, 0, 0);
        CHECK(!fail_ret, "3056 AC2: inject fail returns false");
        CHECK(snapshot_security_event_wal_stats().append_fail >= 1,
              "3056 AC2: SE append-fail counter bumped");
        CHECK(g_wal_append_fail_slo_counters.combined_fail_total.load(std::memory_order_relaxed) >=
                  1,
              "3056 AC2: combined fail");
        CHECK(href_posture(cs, "wal-append-fail-breach") == 1,
              "3056 AC2: posture breach key armed");
        CHECK(g_wal_append_fail_slo_counters.last_would_arm_degraded.load(
                  std::memory_order_relaxed) == 1,
              "3056 AC2: would_arm_degraded");
        CHECK(g_wal_append_fail_slo_counters.arm_degraded_total.load(std::memory_order_relaxed) >=
                  1,
              "3056 AC2: arm_degraded_total");

        std::println("\n--- #3056 AC3: mutation commit stays fail-open ---");
        CHECK(ev.security_event_wal_enabled(), "3056 AC3: WAL still enabled after fail");
        const auto ok_ret = aura::core::security_event_wal::persist_security_event(
            SecurityEventKind::EffectAllow, 7, 78, 1, 0, "test:3056-ac3", "recover", false, 0, 0);
        CHECK(ok_ret, "3056 AC3: later persist succeeds (fail-open)");
        const auto sec_src = read_repo_file("src/compiler/evaluator_security.cpp");
        CHECK(sec_src.find("(void)g_mutation_audit_wal().append") != std::string::npos,
              "3056 AC3: mutation append still discarded (fail-open)");
        CHECK(sec_src.find("Issue #3056") != std::string::npos, "3056 AC3: security.cpp cites");

        ev.disable_security_event_wal();
        fs::remove_all(dir_ac2);

        std::println("\n--- #3056 AC4: additive schema, no rename ---");
        reset_all();
        CHECK(href_posture(cs, "wal-append-fail-total") >= 0 ||
                  href_posture(cs, "schema-epoch-fence-hits-compat") == 2534,
              "3056 AC4: existing posture surface still live");
        const auto wal_src = read_repo_file("src/compiler/evaluator_primitives_security.cpp");
        CHECK(wal_src.find("insert_kv(\"append-fail\"") != std::string::npos,
              "3056 AC4: audit-wal-stats append-fail kept");
        CHECK(wal_src.find("wal-append-fail-breach") != std::string::npos,
              "3056 AC4: additive breach key");
        CHECK(wal_src.find("schema-wal-append-fail-slo") != std::string::npos,
              "3056 AC4: schema-wal-append-fail-slo");

        std::println("\n--- #3056 AC5: both WALs feed one decide ---");
        reset_all();
        apply_production_audit_defaults();
        const auto dir_ac5 = fresh_wal_dir("3056-ac5");
        CHECK(ev.enable_mutation_audit_wal(dir_ac5.string()), "3056 AC5: enable mutation WAL");
        g_wal_append_fail_slo_counters.inject_fail_remaining.store(1, std::memory_order_relaxed);
        AuditWalRecord rec{};
        rec.seq = 1;
        CHECK(!g_mutation_audit_wal().append(rec), "3056 AC5: mutation inject fail");
        CHECK(snapshot_audit_wal_stats().append_fail >= 1, "3056 AC5: mutation append-fail");
        CHECK(href_posture(cs, "wal-append-fail-breach") == 1,
              "3056 AC5: mutation fail arms same key");
        ev.disable_mutation_audit_wal();
        fs::remove_all(dir_ac5);

        WalAppendFailSloInput pin;
        pin.fail_total = 1;
        pin.persisted_total = 0;
        pin.consecutive = 1;
        pin.wal_enabled = true;
        pin.production_defaults = true;
        pin.soft_mode = false;
        const auto d1 = decide_wal_append_fail_slo(pin);
        const auto d2 = decide_wal_append_fail_slo(pin);
        CHECK(d1.would_arm_degraded == d2.would_arm_degraded && d1.breached == d2.breached,
              "3056 AC5: decide is pure");
        CHECK(d1.force_reason == "wal-append-fail-breach", "3056 AC5: force_reason");

        std::println("\n--- #3056 AC6: source-cite + no invent ---");
        const auto slo = read_repo_file("src/core/wal_append_fail_slo.h");
        const auto se_wal = read_repo_file("src/core/security_event_wal.hh");
        const auto mut_wal = read_repo_file("src/core/mutation_audit_wal.hh");
        const auto build = read_repo_file("build.py");
        CHECK(slo.find("kWalAppendFailSloIssue = 3056") != std::string::npos, "3056 AC6: stamp");
        CHECK(se_wal.find("note_wal_append_fail") != std::string::npos, "3056 AC6: SE WAL notes");
        CHECK(mut_wal.find("note_wal_append_fail") != std::string::npos,
              "3056 AC6: mutation WAL notes");
        CHECK(build.find("check_domain_core") != std::string::npos,
              "3056 AC6: build.py wires linter");
        CHECK(read_repo_file("docs/design/3056-wal-append-fail-slo.md").empty(),
              "3056 AC6: no docs/design/3056-* per #1655");
        CHECK(read_repo_file("tests/compiler/test_issue_3056.cpp").empty(),
              "3056 AC6: no test_issue_3056.cpp per #81967");

        apply_dev_audit_defaults();
    }

    // ── Issue #3178: WAL overflow ring must stamp forensic join keys
    // (mutation_id + tenant/fiber/epoch) under fail-closed, not the
    // WAL sequence number. Previously stamped rec.seq which is the
    // WAL-local sequence, NOT a join key for
    // query:security-audit [mutation-id=…] / Typed trail /
    // CapabilityGrant.bound_mutation_id (#3109 residual). The fix is
    // in both inject_fail and fwrite_miss branches of
    // SecurityEventWal::append (security_event_wal.hh).
    {
        std::println("\n--- #3178 AC1/AC2/AC6: overflow stamps mutation_id join key ---");
        using aura::core::wal_slo::g_wal_append_fail_slo_counters;
        using aura::core::wal_slo::reset_wal_append_fail_slo_for_test;
        reset_all();
        reset_wal_append_fail_slo_for_test();
        aura::core::security_event_wal::wal_overflow_ring_clear_for_test();
        ::aura::config::test_setenv("AURA_WAL_APPEND_FAIL_CLOSED", "1", 1);
        apply_production_audit_defaults();

        const auto dir_c = fresh_wal_dir("3178-ac1");
        CHECK(ev.enable_security_event_wal(dir_c.string()),
              "AC1: enable SE WAL under production + fail-closed env");
        CHECK(aura::core::wal_slo::wal_append_fail_closed_active(),
              "AC1: wal_append_fail_closed_active() under env + production");

        // AC1 + AC6: non-zero mid M, tenant T, fiber F, epoch E.
        constexpr std::uint64_t M = 0xDEADBEEFCAFE5EEDULL;
        constexpr std::uint64_t T = 42;
        constexpr std::uint64_t F = 0xCAFE;
        constexpr std::uint64_t E = 99;
        g_wal_append_fail_slo_counters.inject_fail_remaining.store(1, std::memory_order_relaxed);
        const bool fail_ret = aura::core::security_event_wal::persist_security_event(
            SecurityEventKind::EffectDeny, T, M, E, 0, "test:3178-ac1", "inject", true, F, 0);
        CHECK(!fail_ret, "AC1: inject fail returns false under fail-closed");

        const auto depth = aura::core::security_event_wal::wal_overflow_ring_depth();
        CHECK(depth >= 1, "AC1: overflow ring has at least 1 entry");

        auto* ring = aura::core::security_event_wal::wal_overflow_ring_storage();
        const auto head = aura::core::security_event_wal::wal_overflow_ring_head().load(
            std::memory_order_acquire);
        const auto last_idx =
            (head + aura::core::security_event_wal::kWalOverflowRingCapacity - 1) %
            aura::core::security_event_wal::kWalOverflowRingCapacity;
        const auto& ovr = ring[last_idx];
        CHECK(ovr.mid == M, "AC1: overflow mid == record.mutation_id (NOT rec.seq)");
        CHECK(ovr.tenant_id == T, "AC1: overflow tenant_id == record.tenant_id");
        CHECK(ovr.fiber_id == F, "AC1: overflow fiber_id == record.fiber_id");
        CHECK(ovr.epoch == E, "AC1: overflow epoch == record.epoch");
        CHECK(ovr.op == std::string("test:3178-ac1"), "AC1: overflow op == event op");
        CHECK(ovr.reason == std::string("inject_fail"), "AC1: overflow reason == inject_fail");

        // AC6: mid=0 must NOT be synthesized (do not invent process-origin mid).
        aura::core::security_event_wal::wal_overflow_ring_clear_for_test();
        g_wal_append_fail_slo_counters.inject_fail_remaining.store(1, std::memory_order_relaxed);
        (void)aura::core::security_event_wal::persist_security_event(
            SecurityEventKind::EffectDeny, T, /*mid=*/0, E, 0, "test:3178-zero-mid", "zero", true,
            F, 0);
        const auto depth2 = aura::core::security_event_wal::wal_overflow_ring_depth();
        CHECK(depth2 >= 1, "AC6: overflow ring has entry on mid=0 push");
        auto* ring2 = aura::core::security_event_wal::wal_overflow_ring_storage();
        const auto head2 = aura::core::security_event_wal::wal_overflow_ring_head().load(
            std::memory_order_acquire);
        const auto last_idx2 =
            (head2 + aura::core::security_event_wal::kWalOverflowRingCapacity - 1) %
            aura::core::security_event_wal::kWalOverflowRingCapacity;
        CHECK(ring2[last_idx2].mid == 0,
              "AC6: overflow mid == 0 (no synthetic process-origin mid)");

        // AC2: Soft / no-env → overflow ring never written.
        reset_all();
        aura::core::security_event_wal::wal_overflow_ring_clear_for_test();
        ::aura::config::test_unsetenv("AURA_WAL_APPEND_FAIL_CLOSED");
        const auto dir_soft_a = fresh_wal_dir("3178-soft");
        CHECK(ev.enable_security_event_wal(dir_soft_a.string()), "AC2: enable SE WAL under Soft");
        CHECK(!aura::core::wal_slo::wal_append_fail_closed_active(),
              "AC2: wal_append_fail_closed_active() false without env");
        // With Soft mode the fail-closed gate is OFF even with WAL enabled,
        // so the overflow ring stays at depth 0 under inject_fail (path
        // never entered). Force inject_fail to verify.
        g_wal_append_fail_slo_counters.inject_fail_remaining.store(1, std::memory_order_relaxed);
        const bool soft_fail = aura::core::security_event_wal::persist_security_event(
            SecurityEventKind::EffectDeny, T, M, E, 0, "test:3178-soft", "soft", true, F, 0);
        CHECK(!soft_fail, "AC2: Soft inject still returns false (no WAL write)");
        CHECK(aura::core::security_event_wal::wal_overflow_ring_depth() == 0,
              "AC2: overflow ring depth 0 under Soft (fail-closed gate off)");

        ev.disable_security_event_wal();
        fs::remove_all(dir_c);
        fs::remove_all(dir_soft_a);
    }

    // ── Issue #3338: mid lookup window + optional segment retention ──
    {
        using aura::core::security_event_wal::SecurityEventWalRecord;
        using aura::core::wal_slo::kWalMidLookupSegmentsProduction;
        using aura::core::wal_slo::kWalMidLookupSegmentsSoft;
        using aura::core::wal_slo::kWalMidLookupWindowIssue;
        using aura::core::wal_slo::wal_max_segments_retention;
        using aura::core::wal_slo::wal_mid_lookup_segments;

        std::println("\n--- #3338 AC1: Soft / WAL-off zero cost ---");
        reset_all();
        ::aura::config::test_unsetenv("AURA_WAL_MID_LOOKUP_SEGMENTS");
        ::aura::config::test_unsetenv("AURA_WAL_MAX_SEGMENTS");
        CHECK(kWalMidLookupWindowIssue == 3338, "3338 AC: issue stamp");
        CHECK(wal_mid_lookup_segments() == kWalMidLookupSegmentsSoft,
              "3338 AC1: Soft lookup default 2");
        // Issue #4520: unset retention now defaults to kWalDefaultMaxSegments
        // (was 0 = no prune) so the default dir cannot grow unbounded.
        CHECK(wal_max_segments_retention() == ::aura::core::wal_slo::kWalDefaultMaxSegments,
              "4520/3338 AC1: unset retention = default cap (no longer 0)");
        CHECK(href_posture(cs, "wal-mid-lookup-segments") ==
                  static_cast<std::int64_t>(kWalMidLookupSegmentsSoft),
              "3338 AC1: posture Soft window 2");
        CHECK(href_posture(cs, "wal-max-segments-retention") ==
                  static_cast<std::int64_t>(::aura::core::wal_slo::kWalDefaultMaxSegments),
              "4520/3338 AC1: posture surfaces default retention");
        CHECK(href_posture(cs, "wal-segment-prune-total") == 0, "3338 AC1: prune 0 WAL-off");
        CHECK(href_posture(cs, "schema-aura-core-wal-slo-k-wal-mid-lookup-window") ==
                  kWalMidLookupWindowIssue,
              "3338 AC1: schema-aura-core-wal-slo-k-wal-mid-lookup-window");
        CHECK(href_wal_stats(cs, "wal-mid-lookup-segments") ==
                  static_cast<std::int64_t>(kWalMidLookupSegmentsSoft),
              "3338 AC1: audit-wal-stats Soft window");
        const auto off_ret = aura::core::security_event_wal::persist_security_event(
            SecurityEventKind::EffectDeny, 1, 3338, 1, 0, "test:3338-off", "off", true, 0, 0);
        CHECK(!off_ret, "3338 AC1: persist short-circuits when WAL off");
        CHECK(snapshot_security_event_wal_stats().segment_prune_total == 0,
              "3338 AC1: no prune counter bump WAL-off");

        std::println("\n--- #3338 AC2: rotate ≥3, lookup window still hits ---");
        reset_all();
        apply_production_audit_defaults();
        ::aura::config::test_unsetenv("AURA_WAL_MAX_SEGMENTS");
        ::aura::config::test_setenv("AURA_WAL_MID_LOOKUP_SEGMENTS", "8", 1);
        CHECK(wal_mid_lookup_segments() == 8, "3338 AC2: env lookup 8");
        CHECK(href_posture(cs, "wal-mid-lookup-segments") == 8, "3338 AC2: posture env window");
        const auto dir_ac2 = fresh_wal_dir("3338-ac2");
        CHECK(ev.enable_security_event_wal(dir_ac2.string()), "3338 AC2: enable SE WAL");
        g_security_event_wal().set_rotate_bytes(sizeof(SecurityEventWalRecord) * 4);
        constexpr std::uint64_t kEarlyMid = 3338001;
        CHECK(aura::core::security_event_wal::persist_security_event(
                  SecurityEventKind::EffectDeny, 9, kEarlyMid, 1, kEffectMutate, "op-3338",
                  "early-mid", true, 3, now_ms()),
              "3338 AC2: persist early mid");
        for (std::uint64_t i = 1; i < 20; ++i) {
            (void)aura::core::security_event_wal::persist_security_event(
                SecurityEventKind::EffectAllow, 9, 50000 + i, 1, kEffectMutate, "fill-3338", "fill",
                false, 3, now_ms());
        }
        CHECK(snapshot_security_event_wal_stats().rotate_total >= 3,
              "3338 AC2: rotate ≥ 3 segments");
        CHECK(g_security_event_wal().find_recent_by_mutation_id(kEarlyMid, /*max_segments=*/2) ==
                  std::nullopt,
              "3338 AC4: explicit max_segments=2 may miss after ≥3 rotates");
        auto hit8 =
            g_security_event_wal().find_recent_by_mutation_id(kEarlyMid, wal_mid_lookup_segments());
        CHECK(hit8.has_value(), "3338 AC2: lookup window hits early mid after ≥3 rotates");
        if (hit8)
            CHECK(hit8->mutation_id == kEarlyMid, "3338 AC2: rec mid");
        CHECK(href_posture(cs, "wal-max-segments-retention") ==
                  static_cast<std::int64_t>(::aura::core::wal_slo::kWalDefaultMaxSegments),
              "4520/3338 AC2: unset retention surfaced as default cap");
        ev.disable_security_event_wal();
        g_security_event_wal().set_rotate_bytes(
            aura::core::security_event_wal::kDefaultRotateBytes);
        fs::remove_all(dir_ac2);

        std::println("\n--- #3338 AC3: AURA_WAL_MAX_SEGMENTS=4 prunes ---");
        reset_all();
        apply_production_audit_defaults();
        ::aura::config::test_setenv("AURA_WAL_MAX_SEGMENTS", "4", 1);
        ::aura::config::test_setenv("AURA_WAL_MID_LOOKUP_SEGMENTS", "8", 1);
        CHECK(wal_max_segments_retention() == 4, "3338 AC3: retention 4");
        CHECK(href_posture(cs, "wal-max-segments-retention") == 4, "3338 AC3: posture retention");
        const auto dir_ac3 = fresh_wal_dir("3338-ac3");
        CHECK(ev.enable_security_event_wal(dir_ac3.string()), "3338 AC3: enable SE WAL");
        g_security_event_wal().set_rotate_bytes(sizeof(SecurityEventWalRecord) * 4);
        for (std::uint64_t i = 0; i < 24; ++i) {
            (void)aura::core::security_event_wal::persist_security_event(
                SecurityEventKind::EffectAllow, 9, 60000 + i, 1, kEffectMutate, "prune-3338",
                "fill", false, 3, now_ms());
        }
        const auto se_files = count_wal_prefix(dir_ac3, "security-event-");
        CHECK(se_files <= 4, "3338 AC3: disk SE segments ≤ 4");
        CHECK(snapshot_security_event_wal_stats().segment_prune_total >= 1,
              "3338 AC3: SE prune_total incremented");
        CHECK(href_posture(cs, "wal-segment-prune-total") >= 1, "3338 AC3: posture prune-total");
        CHECK(href_wal_stats(cs, "wal-segment-prune-total") >= 1,
              "3338 AC3: audit-wal-stats prune-total");
        ev.disable_security_event_wal();
        g_security_event_wal().set_rotate_bytes(
            aura::core::security_event_wal::kDefaultRotateBytes);
        fs::remove_all(dir_ac3);

        std::println("\n--- #3338 AC3 mutation WAL prune lockstep ---");
        reset_all();
        apply_production_audit_defaults();
        ::aura::config::test_setenv("AURA_WAL_MAX_SEGMENTS", "4", 1);
        const auto dir_mut = fresh_wal_dir("3338-mut");
        CHECK(ev.enable_mutation_audit_wal(dir_mut.string()), "3338 AC3: enable mutation WAL");
        g_mutation_audit_wal().set_rotate_bytes(sizeof(AuditWalRecord) * 4);
        constexpr std::uint64_t kMutMid = 3338002;
        for (int i = 0; i < 24; ++i) {
            AuditWalRecord rec{};
            rec.seq = static_cast<std::uint64_t>(i + 1);
            rec.provenance_mutation_id =
                (i == 0) ? kMutMid : 70000u + static_cast<std::uint64_t>(i);
            rec.tenant_id = 7;
            (void)g_mutation_audit_wal().append(rec);
        }
        CHECK(count_wal_prefix(dir_mut, "audit-") <= 4, "3338 AC3: disk audit segments ≤ 4");
        CHECK(snapshot_audit_wal_stats().segment_prune_total >= 1,
              "3338 AC3: mutation prune_total");
        CHECK(g_mutation_audit_wal().find_recent_by_provenance_mutation_id(kMutMid, 2) ==
                  std::nullopt,
              "3338 AC4: explicit 2 misses pruned/old mutation mid");
        ev.disable_mutation_audit_wal();
        g_mutation_audit_wal().set_rotate_bytes(aura::core::audit_wal::kDefaultRotateBytes);
        fs::remove_all(dir_mut);

        std::println("\n--- #3338 AC5: production default window 8; no invent ---");
        reset_all();
        apply_production_audit_defaults();
        ::aura::config::test_unsetenv("AURA_WAL_MID_LOOKUP_SEGMENTS");
        ::aura::config::test_unsetenv("AURA_WAL_MAX_SEGMENTS");
        CHECK(wal_mid_lookup_segments() == kWalMidLookupSegmentsProduction,
              "3338 AC5: production default lookup 8");
        CHECK(href_posture(cs, "wal-overflow-ring-depth") >= 0, "3338 AC4: #3109 key retained");
        const auto se_src = read_repo_file("src/core/security_event_wal.hh");
        CHECK(se_src.find("max_segments = 2") != std::string::npos,
              "3338 AC4: find_recent default still 2");
        CHECK(se_src.find("prune_old_segments_unlocked") != std::string::npos,
              "3338 AC3: SE prune on rotate");
        const auto mut_src = read_repo_file("src/core/mutation_audit_wal.hh");
        CHECK(mut_src.find("prune_old_segments_unlocked") != std::string::npos,
              "3338 AC3: mutation prune on rotate");
        CHECK(read_repo_file("docs/design/3338-wal-mid-lookup-window.md").empty(),
              "ac3338_5_no_invent");
        CHECK(read_repo_file("tests/compiler/test_issue_3338.cpp").empty(),
              "3338 AC5: no test_issue_3338.cpp");
        apply_dev_audit_defaults();
        ::aura::config::test_unsetenv("AURA_WAL_MID_LOOKUP_SEGMENTS");
        ::aura::config::test_unsetenv("AURA_WAL_MAX_SEGMENTS");
    }

    // ── Issue #3465: mutation WAL → SE rebuild must not rewrite reason ──
    {
        using aura::core::security_event_wal::persist_security_event;

        std::println("\n--- #3465 AC1/AC5: sidecar present keeps original reason ---");
        reset_all();
        apply_production_audit_defaults();
        const auto dir_ac1 = fresh_wal_dir("3465-ac1");
        CHECK(ev.enable_mutation_audit_wal(dir_ac1.string()), "3465 AC1: enable both WALs");
        constexpr std::uint64_t kMid = 3465001;
        constexpr const char* kReason = "mid-fallback-refused";
        emit_security_event_durable(SecurityEventKind::EffectDeny, /*tenant=*/11, kMid, /*epoch=*/7,
                                    kEffectMutate, "resolve-audit-mid", kReason, /*denied=*/true,
                                    /*fiber=*/3);
        const auto pre_reason = href_evol_reason(cs, kMid);
        CHECK(pre_reason == kReason, "3465 AC1: live last-se-reason is mid-fallback-refused");
        ev.disable_mutation_audit_wal();
        reset_security_event_ring_for_test();
        reset_audit_wal_for_test();
        reset_security_event_wal_for_test();
        CHECK(g_security_event_ring().seq.load(std::memory_order_relaxed) == 0,
              "3465 AC1: ring cleared for restart sim");
        CompilerService cs_restart;
        CHECK(cs_restart.evaluator().enable_mutation_audit_wal(dir_ac1.string()),
              "3465 AC1: re-enable (sidecar replay)");
        const auto* hit = find_se_by_mid(kMid);
        CHECK(hit != nullptr, "3465 AC1: sidecar restored the deny mid");
        if (hit) {
            CHECK(std::string_view(hit->reason) == kReason,
                  "3465 AC1: ring reason unchanged after sidecar replay");
            CHECK(std::string_view(hit->reason) != "wal-replay-deny",
                  "3465 AC3: invented wal-replay-deny gone");
        }
        CHECK(href_evol_reason(cs_restart, kMid) == kReason,
              "3465 AC5: last-se-reason equals pre-restart reason");
        cs_restart.evaluator().disable_mutation_audit_wal();
        fs::remove_all(dir_ac1);

        std::println("\n--- #3465 AC2/AC3: mutation-only v1 dir, no phantom mid ---");
        reset_all();
        const auto dir_ac2 = fresh_wal_dir("3465-ac2");
        AuditWalRecord zero{};
        zero.seq = 5;
        zero.provenance_mutation_id = 0;
        zero.effect_denied = 1;
        zero.tenant_id = 8;
        std::memcpy(zero.op, "zero-mid", 8);
        AuditWalRecord stored{};
        stored.seq = 1;
        stored.provenance_mutation_id = 3465002;
        stored.effect_denied = 1;
        stored.tenant_id = 8;
        stored.epoch = 4;
        std::memcpy(stored.op, "stored-mid", 10);
        write_v1_audit_segment(dir_ac2, {zero, stored});
        CHECK(ev.enable_mutation_audit_wal(dir_ac2.string()),
              "3465 AC2: enable on mutation-only v1 dir");
        CHECK(find_se_by_mid(5) == nullptr, "3465 AC2: seq is never used as mutation_id");
        CHECK(find_se_by_mid(1) == nullptr,
              "3465 AC2: phantom mid=1 not minted from seq==0 fallback");
        const auto* legacy = find_se_by_mid(3465002);
        CHECK(legacy != nullptr, "3465 AC2: real provenance mid rebuilt");
        if (legacy) {
            CHECK(std::string_view(legacy->reason) == "wal-replay-legacy",
                  "3465 AC3: v1 empty tail → wal-replay-legacy");
            CHECK(std::string_view(legacy->reason) != "wal-replay-deny",
                  "3465 AC3: wal-replay-deny gone from rebuild");
        }
        ev.disable_mutation_audit_wal();
        fs::remove_all(dir_ac2);

        std::println("\n--- #3465 AC3: stored reason tail round-trips without sidecar ---");
        reset_all();
        const auto dir_ac3 = fresh_wal_dir("3465-ac3");
        CHECK(ev.enable_mutation_audit_wal(dir_ac3.string()), "3465 AC3: enable");
        constexpr std::uint64_t kStoredMid = 3465003;
        constexpr const char* kStoredReason = "invariant-denied: type-proof tenant=9 op=mutate";
        const auto rec = make_record(3, now_ms(), 2, 0, 0, 0, "mutate", kEffectMutate, 9,
                                     kStoredMid, 4, true, kStoredReason);
        CHECK(g_mutation_audit_wal().append(rec), "3465 AC3: persist reason tail");
        ev.disable_mutation_audit_wal();
        // Drop sidecar so fallback rebuild is the only SE source.
        for (auto& ent : fs::directory_iterator(dir_ac3)) {
            const auto name = ent.path().filename().string();
            if (name.rfind("security-event-", 0) == 0)
                fs::remove(ent.path());
        }
        reset_security_event_ring_for_test();
        reset_audit_wal_for_test();
        reset_security_event_wal_for_test();
        CHECK(ev.enable_mutation_audit_wal(dir_ac3.string()), "3465 AC3: replay mutation-only");
        const auto* stored_hit = find_se_by_mid(kStoredMid);
        CHECK(stored_hit != nullptr, "3465 AC3: stored mid rebuilt");
        if (stored_hit) {
            CHECK(std::string_view(stored_hit->reason) == kStoredReason,
                  "3465 AC3: stored reason restored");
        }
        ev.disable_mutation_audit_wal();
        fs::remove_all(dir_ac3);

        std::println("\n--- #3465 AC4: Soft / WAL-off no replay I/O ---");
        reset_all();
        apply_dev_audit_defaults();
        CHECK(!ev.mutation_audit_wal_enabled(), "3465 AC4: mutation WAL off");
        CHECK(!ev.security_event_wal_enabled(), "3465 AC4: sidecar off");
        const auto off_ret = persist_security_event(SecurityEventKind::EffectDeny, 1, 3465004, 1, 0,
                                                    "test:3465-off", "off", true, 0, 0);
        CHECK(!off_ret, "3465 AC4: persist short-circuits when WAL off");
        CHECK(snapshot_audit_wal_stats().persisted == 0, "3465 AC4: no mutation WAL I/O");
        CHECK(snapshot_security_event_wal_stats().persisted == 0, "3465 AC4: no sidecar I/O");
        CHECK(snapshot_audit_wal_stats().replay_count == 0, "3465 AC4: no mutation replay");
        CHECK(snapshot_security_event_wal_stats().replay_count == 0, "3465 AC4: no sidecar replay");

        std::println("\n--- #3465 AC6: source-cite + no invent ---");
        const auto sec_src = read_repo_file("src/compiler/evaluator_security.cpp");
        const auto wal_src = read_repo_file("src/core/mutation_audit_wal.hh");
        CHECK(sec_src.find("wal-replay-legacy") != std::string::npos, "3465 AC3: legacy tag");
        CHECK(sec_src.find("wal-replay-deny") == std::string::npos,
              "3465 AC3: wal-replay-deny removed from rebuild");
        CHECK(sec_src.find("wal-replay-allow") == std::string::npos,
              "3465 AC3: wal-replay-allow removed from rebuild");
        CHECK(sec_src.find("Issue #3465") != std::string::npos, "3465 AC6: security.cpp cites");
        CHECK(wal_src.find("kAuditWalReasonTailMarker") != std::string::npos,
              "3465 AC6: additive tail marker");
        CHECK(wal_src.find("kAuditWalVersion = 2") == std::string::npos,
              "3465 AC6: mutation WAL version stays 1");
        CHECK(read_repo_file("docs/design/3465-wal-replay-reason.md").empty(),
              "3465 AC6: no docs/design/3465-* per #1655");
        CHECK(read_repo_file("tests/compiler/test_issue_3465.cpp").empty(),
              "3465 AC6: no test_issue_3465.cpp per #81967");
        apply_dev_audit_defaults();
    }

    // Issue #3500: force_wal process-wide enable hydrates the SE ring
    // (Evaluator::enable_security_event_wal already did; defaults did not).
    {
        std::println("\n--- #3500: force_wal enable hydrates SE ring ---");
        reset_all();
        const auto dir = fresh_wal_dir("3500");
        CHECK(ev.enable_security_event_wal(dir.string()), "3500 AC1: seed enable");
        const auto ts = now_ms();
        for (std::uint64_t i = 0; i < 3; ++i) {
            CHECK(aura::core::security_event_wal::persist_security_event(
                      SecurityEventKind::EffectDeny, 77, 350000 + i, 11, kEffectMutate,
                      "test:3500-hydrate", "3500-reason", true, static_cast<std::int64_t>(i), ts),
                  "3500 AC1: persist seed");
        }
        ev.disable_security_event_wal();
        reset_security_event_ring_for_test();
        CHECK(g_security_event_ring().seq.load(std::memory_order_relaxed) == 0,
              "3500 AC1: ring empty after restart sim");
        ::aura::config::test_setenv("AURA_MUTATION_AUDIT_WAL", dir.string().c_str(), 1);
        ::aura::config::test_unsetenv("AURA_SANDBOX");
        set_mode(SandboxMode::Restricted);
        aura::compiler::security::apply_production_security_defaults();
        const auto seq = g_security_event_ring().seq.load(std::memory_order_relaxed);
        CHECK(seq >= 3, "3500 AC1: ring.seq >= 3 after force_wal hydrate");
        CHECK(g_security_event_ring().total.load(std::memory_order_relaxed) >= 3,
              "3500 AC1: ring.total >= 3");
        CHECK(find_se_by_mid(350000) != nullptr && find_se_by_mid(350002) != nullptr,
              "3500 AC1: seed mids joinable without :durable");
        const auto* hit = find_se_by_mid(350001);
        CHECK(hit && std::string_view(hit->reason).find("3500-reason") != std::string::npos,
              "3500 AC1: reason restored");
        CHECK(g_security_event_wal().is_enabled(), "3500 AC1: SE WAL enabled");
        ::aura::config::test_unsetenv("AURA_MUTATION_AUDIT_WAL");
        ev.disable_security_event_wal();
        fs::remove_all(dir);

        std::println("\n--- #3500 AC3: Soft / sandbox=off does not hydrate ---");
        reset_all();
        ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
        set_mode(SandboxMode::Off);
        apply_dev_audit_defaults();
        aura::compiler::security::apply_production_security_defaults();
        CHECK(!g_security_event_wal().is_enabled(), "3500 AC3: Soft does not enable SE WAL");
        ::aura::config::test_unsetenv("AURA_SANDBOX");
        reset_all();

        const auto def = read_repo_file("src/compiler/security_defaults.hh");
        const auto walh = read_repo_file("src/core/security_event_wal.hh");
        CHECK(walh.find("hydrate_security_event_ring_from_wal_replay") != std::string::npos,
              "3500 AC4: shared hydrate helper");
        CHECK(def.find("hydrate_security_event_ring_from_wal_replay") != std::string::npos,
              "3500 AC4: force_wal calls hydrate");
        CHECK(def.find("nullptr, 0") == std::string::npos ||
                  def.find("&replay, kSecurityEventRingSize") != std::string::npos,
              "3500 AC4: SE enable passes replay buffer");
        CHECK(read_repo_file("tests/compiler/test_issue_3500.cpp").empty(),
              "3500 AC5: no test_issue_3500.cpp");
        CHECK(read_repo_file("docs/design/3500-force-wal-hydrate.md").empty(),
              "3500 AC5: no docs/design/3500-*");
        apply_dev_audit_defaults();
    }

    // ── Issue #3806: WAL overflow wrap counter + Agent faces ─────────
    {
        std::println("\n--- #3806 AC1/AC2/AC3: overflow wrap counter + Agent faces ---");
        using aura::core::security_event_wal::kWalOverflowRingCapacity;
        using aura::core::security_event_wal::kWalOverflowWrapIssue;
        using aura::core::security_event_wal::wal_overflow_find_by_mid;
        using aura::core::security_event_wal::wal_overflow_ring_clear_for_test;
        using aura::core::security_event_wal::wal_overflow_ring_depth;
        using aura::core::security_event_wal::wal_overflow_ring_full;
        using aura::core::security_event_wal::wal_overflow_ring_push;
        using aura::core::security_event_wal::wal_overflow_ring_wrap_total;
        using aura::core::security_event_wal::WalOverflowRecord;

        reset_all();
        wal_overflow_ring_clear_for_test();
        CompilerService cs;

        // Soft / Off: wrap=0, depth=0, full=0 (AC3 — no push today).
        CHECK(wal_overflow_ring_wrap_total().load(std::memory_order_relaxed) == 0,
              "3806 AC3: wrap_total=0 Soft/Off");
        CHECK(wal_overflow_ring_depth() == 0, "3806 AC3: depth=0 Soft/Off");
        CHECK(!wal_overflow_ring_full(), "3806 AC3: full=0 Soft/Off");
        CHECK(href_posture(cs, "wal-overflow-wrap-total") == 0, "3806 AC2: posture wrap=0 Soft");
        CHECK(href_posture(cs, "wal-overflow-full") == 0, "3806 AC2: posture full=0 Soft");
        CHECK(href_posture(cs, "wal-overflow-ring-depth") == 0, "3806 AC2: posture depth=0 Soft");
        CHECK(href_posture(cs, "schema-aura-core-security-event-wal-k-wal-overflow-wrap") ==
                  kWalOverflowWrapIssue,
              "3806 AC2: schema-aura-core-security-event-wal-k-wal-overflow-wrap");
        CHECK(href_posture(cs, "signature-aura-core-security-event-wal-k-wal-overflow-wrap") ==
                  kWalOverflowWrapIssue,
              "3806 AC2: signature-aura-core-security-event-wal-k-wal-overflow-wrap");

        auto href_audit_stats = [&](std::string_view key) -> std::int64_t {
            auto r = cs.eval(std::format(
                "(hash-ref (engine:metrics \"query:security-audit-stats\") \"{}\")", key));
            if (!r || !is_int(*r))
                return -1;
            return as_int(*r);
        };
        auto href_evol = [&](std::string_view key) -> std::int64_t {
            auto r = cs.eval(std::format(
                "(hash-ref (engine:metrics \"query:evolution-audit-decision\") \"{}\")", key));
            if (!r || !is_int(*r))
                return -1;
            return as_int(*r);
        };
        CHECK(href_audit_stats("wal-overflow-wrap-total") == 0, "3806 AC2: audit-stats wrap=0");
        CHECK(href_evol("wal-overflow-wrap-total") == 0, "3806 AC2: evolution wrap=0 Soft");
        CHECK(href_wal_stats(cs, "wal-overflow-wrap-total") == 0,
              "3806 AC2: audit-wal-stats wrap=0 Soft");

        // Fill to capacity — wrap stays 0 (no overwrite yet).
        for (std::uint32_t i = 0; i < kWalOverflowRingCapacity; ++i) {
            WalOverflowRecord rec{};
            rec.mid = i + 1; // earliest mid=1
            rec.reason = "test:3806-fill";
            CHECK(wal_overflow_ring_push(rec), "3806: fill push ok");
        }
        CHECK(wal_overflow_ring_full(), "3806 AC1: ring full after 256");
        CHECK(wal_overflow_ring_wrap_total().load(std::memory_order_relaxed) == 0,
              "3806 AC1: wrap_total=0 before overwrite");
        CHECK(wal_overflow_find_by_mid(1) != nullptr, "3806 AC1: earliest mid still findable");

        // Push 44 more → wrap >= 44; mid=1 overwritten / gone.
        constexpr std::uint32_t kExtra = 44;
        for (std::uint32_t i = 0; i < kExtra; ++i) {
            WalOverflowRecord rec{};
            rec.mid = 10000 + i;
            rec.reason = "test:3806-wrap";
            CHECK(wal_overflow_ring_push(rec), "3806 Soft: overwrite push ok");
        }
        const auto wraps = wal_overflow_ring_wrap_total().load(std::memory_order_relaxed);
        CHECK(wraps >= kExtra, "3806 AC1: wrap_total >= overwrite count");
        CHECK(wal_overflow_find_by_mid(1) == nullptr, "3806 AC1: earliest mid vanished after wrap");
        CHECK(wal_overflow_find_by_mid(10000 + kExtra - 1) != nullptr,
              "3806 AC1: newest mid still findable");
        CHECK(href_posture(cs, "wal-overflow-wrap-total") >= static_cast<std::int64_t>(kExtra),
              "3806 AC2: posture wrap face after storm");
        CHECK(href_posture(cs, "wal-overflow-full") == 1, "3806 AC2: posture full=1");
        CHECK(href_posture(cs, "wal-overflow-ring-depth") ==
                  static_cast<std::int64_t>(kWalOverflowRingCapacity),
              "3806 AC2: posture depth=capacity");
        CHECK(href_audit_stats("wal-overflow-wrap-total") >= static_cast<std::int64_t>(kExtra),
              "3806 AC2: security-audit-stats wrap face");
        CHECK(href_evol("wal-overflow-wrap-total") >= static_cast<std::int64_t>(kExtra),
              "3806 AC2: evolution-audit-decision wrap face");
        CHECK(href_wal_stats(cs, "wal-overflow-wrap-total") >= static_cast<std::int64_t>(kExtra),
              "3806 AC2: audit-wal-stats wrap face");

        // Inject path also bumps wrap once ring is full (production fail-closed).
        ::aura::config::test_setenv("AURA_WAL_APPEND_FAIL_CLOSED", "1", 1);
        apply_production_audit_defaults();
        const auto dir = fresh_wal_dir("3806-inject");
        CHECK(cs.evaluator().enable_security_event_wal(dir.string()), "3806: enable SE WAL");
        CHECK(aura::core::wal_slo::wal_append_fail_closed_active(), "3806: fail-closed active");
        const auto wrap_before = wal_overflow_ring_wrap_total().load(std::memory_order_relaxed);
        aura::core::wal_slo::g_wal_append_fail_slo_counters.inject_fail_remaining.store(
            1, std::memory_order_relaxed);
        const bool fail_ret = aura::core::security_event_wal::persist_security_event(
            SecurityEventKind::EffectDeny, 7, 0x3806ULL, 1, 0, "test:3806-inject", "inject", true,
            1, 0);
        CHECK(!fail_ret, "3806: inject fail returns false");
        CHECK(wal_overflow_ring_wrap_total().load(std::memory_order_relaxed) == wrap_before + 1,
              "3806 AC1: inject full-ring bumps wrap");
        cs.evaluator().disable_security_event_wal();
        fs::remove_all(dir);
        ::aura::config::test_unsetenv("AURA_WAL_APPEND_FAIL_CLOSED");

        // Source-cite / no-invent.
        const auto sew = read_repo_file("src/core/security_event_wal.hh");
        const auto sec = read_repo_file("src/compiler/evaluator_primitives_security.cpp");
        const auto build = read_repo_file("build.py");
        CHECK(sew.find("security_event_wal_overflow_wrap_total") != std::string::npos,
              "3806 AC1: counter name in WAL header");
        CHECK(sew.find("kWalOverflowWrapIssue = 3806") != std::string::npos, "3806: issue stamp");
        CHECK(sec.find("wal-overflow-wrap-total") != std::string::npos, "3806 AC2: prim key");
        CHECK(sec.find("wal-overflow-full") != std::string::npos, "3806 AC2: full key");
        CHECK(sec.find("\"wal-overflow-ring-depth\"") != std::string::npos,
              "3806 AC2: depth key not renamed");
        CHECK(build.find("check_domain_core") != std::string::npos, "3806: build.py wires linter");
        CHECK(read_repo_file("tests/compiler/test_issue_3806.cpp").empty(),
              "3806: no invent test_issue_3806.cpp");
        CHECK(read_repo_file("docs/design/3806-wal-overflow-wrap.md").empty(),
              "3806: no docs/design/3806-*");

        wal_overflow_ring_clear_for_test();
        CHECK(wal_overflow_ring_wrap_total().load(std::memory_order_relaxed) == 0,
              "3806: clear_for_test resets wrap");
        reset_all();
    }

    // ── Issue #3838: refuse-on-wrap under production fail-closed ─────
    {
        std::println("\n--- #3838 AC1/AC2/AC3/AC4: wrap refuse + Agent faces ---");
        using aura::core::security_event_wal::kWalOverflowRingCapacity;
        using aura::core::security_event_wal::kWalOverflowWrapRefuseIssue;
        using aura::core::security_event_wal::wal_overflow_find_by_mid;
        using aura::core::security_event_wal::wal_overflow_ring_clear_for_test;
        using aura::core::security_event_wal::wal_overflow_ring_depth;
        using aura::core::security_event_wal::wal_overflow_ring_full;
        using aura::core::security_event_wal::wal_overflow_ring_push;
        using aura::core::security_event_wal::wal_overflow_ring_wrap_refuse_total;
        using aura::core::security_event_wal::wal_overflow_ring_wrap_total;
        using aura::core::security_event_wal::WalOverflowRecord;

        reset_all();
        wal_overflow_ring_clear_for_test();
        CompilerService cs;

        // Soft / Off: refuse_total=0 (AC4 — Soft zero-cost / no fail-closed).
        CHECK(wal_overflow_ring_wrap_refuse_total().load(std::memory_order_relaxed) == 0,
              "3838 AC4: refuse_total=0 Soft/Off");
        CHECK(href_posture(cs, "wal-overflow-wrap-refuse-total") == 0,
              "3838 AC4: posture refuse=0 Soft");
        CHECK(href_posture(cs, "schema-aura-core-security-event-wal-k-wal-overflow-wrap-refuse") ==
                  kWalOverflowWrapRefuseIssue,
              "3838 AC2: schema-aura-core-security-event-wal-k-wal-overflow-wrap-refuse Soft");
        CHECK(
            href_posture(cs, "signature-aura-core-security-event-wal-k-wal-overflow-wrap-refuse") ==
                kWalOverflowWrapRefuseIssue,
            "3838 AC2: signature-aura-core-security-event-wal-k-wal-overflow-wrap-refuse Soft");

        // Soft overwrite still allowed when fail-closed inactive (AC4).
        for (std::uint32_t i = 0; i < kWalOverflowRingCapacity; ++i) {
            WalOverflowRecord rec{};
            rec.mid = i + 1;
            rec.reason = "test:3838-soft-fill";
            CHECK(wal_overflow_ring_push(rec), "3838 Soft: fill push ok");
        }
        WalOverflowRecord soft_ovr{};
        soft_ovr.mid = 999001;
        soft_ovr.reason = "test:3838-soft-wrap";
        CHECK(wal_overflow_ring_push(soft_ovr), "3838 Soft: overwrite still ok");
        CHECK(wal_overflow_ring_wrap_total().load(std::memory_order_relaxed) >= 1,
              "3838 Soft: wrap bumps on Soft overwrite");
        CHECK(wal_overflow_ring_wrap_refuse_total().load(std::memory_order_relaxed) == 0,
              "3838 Soft: refuse_total stays 0");
        CHECK(wal_overflow_find_by_mid(1) == nullptr, "3838 Soft: earliest mid overwritten");

        wal_overflow_ring_clear_for_test();

        // Production fail-closed: fill → refuse on wrap (no silent mid loss).
        ::aura::config::test_setenv("AURA_WAL_APPEND_FAIL_CLOSED", "1", 1);
        apply_production_audit_defaults();
        CHECK(aura::core::wal_slo::wal_append_fail_closed_active(), "3838: fail-closed active");

        for (std::uint32_t i = 0; i < kWalOverflowRingCapacity; ++i) {
            WalOverflowRecord rec{};
            rec.mid = i + 1; // earliest mid=1
            rec.reason = "test:3838-fc-fill";
            CHECK(wal_overflow_ring_push(rec), "3838 AC1: fill under fail-closed ok");
        }
        CHECK(wal_overflow_ring_full(), "3838 AC1: ring full");
        CHECK(wal_overflow_ring_wrap_total().load(std::memory_order_relaxed) == 0,
              "3838 AC1: wrap=0 before refuse");
        CHECK(wal_overflow_find_by_mid(1) != nullptr, "3838 AC1: earliest mid parked");

        constexpr std::uint32_t kRefuse = 40;
        for (std::uint32_t i = 0; i < kRefuse; ++i) {
            WalOverflowRecord rec{};
            rec.mid = 20000 + i;
            rec.reason = "test:3838-refuse";
            CHECK(!wal_overflow_ring_push(rec), "3838 AC1: push refuses on wrap");
        }
        const auto wraps = wal_overflow_ring_wrap_total().load(std::memory_order_relaxed);
        const auto refuses = wal_overflow_ring_wrap_refuse_total().load(std::memory_order_relaxed);
        CHECK(wraps >= kRefuse, "3838 AC1: wrap_total >= refuse count");
        CHECK(refuses >= kRefuse, "3838 AC1: refuse_total >= refuse count");
        CHECK(wal_overflow_find_by_mid(1) != nullptr,
              "3838 AC1: earliest mid preserved (no overwrite)");
        CHECK(wal_overflow_find_by_mid(20000) == nullptr, "3838 AC1: refused mid never parked");
        CHECK(href_posture(cs, "wal-overflow-wrap-refuse-total") >=
                  static_cast<std::int64_t>(kRefuse),
              "3838 AC2: posture refuse face");
        CHECK(href_posture(cs, "wal-overflow-wrap-total") >= static_cast<std::int64_t>(kRefuse),
              "3838 AC2: posture wrap face after refuse storm");
        CHECK(href_wal_stats(cs, "wal-overflow-wrap-refuse-total") >=
                  static_cast<std::int64_t>(kRefuse),
              "3838 AC2: audit-wal-stats refuse face");

        auto href_audit_stats = [&](std::string_view key) -> std::int64_t {
            auto r = cs.eval(std::format(
                "(hash-ref (engine:metrics \"query:security-audit-stats\") \"{}\")", key));
            if (!r || !is_int(*r))
                return -1;
            return as_int(*r);
        };
        auto href_evol = [&](std::string_view key) -> std::int64_t {
            auto r = cs.eval(std::format(
                "(hash-ref (engine:metrics \"query:evolution-audit-decision\") \"{}\")", key));
            if (!r || !is_int(*r))
                return -1;
            return as_int(*r);
        };
        CHECK(href_audit_stats("wal-overflow-wrap-refuse-total") >=
                  static_cast<std::int64_t>(kRefuse),
              "3838 AC2: security-audit-stats refuse face");
        CHECK(href_evol("wal-overflow-wrap-refuse-total") >= static_cast<std::int64_t>(kRefuse),
              "3838 AC2: evolution refuse face");

        // AC2: Agent face wrap-evicted vs never-emitted on durable join.
        const auto dir = fresh_wal_dir("3838-durable");
        CHECK(cs.evaluator().enable_security_event_wal(dir.string()), "3838: enable SE WAL");
        // Never-emitted mid while wrap storm active → overflow_wrap_evicted.
        CHECK(href_evol_reason(cs, 20000) == "overflow_wrap_evicted",
              "3838 AC2: refused mid → overflow_wrap_evicted");
        // Parked mid still joins from overflow reason (not wrap-evicted).
        CHECK(href_evol_reason(cs, 1) == "test:3838-fc-fill",
              "3838 AC2: parked mid joins overflow reason");
        // Clear wrap → never-emitted mid returns empty (distinguish).
        wal_overflow_ring_clear_for_test();
        CHECK(href_evol_reason(cs, 424242) == "",
              "3838 AC2: never-emitted (wrap=0) → empty reason");

        // AC3: inject >256 under fail-closed → wrap_total >= 1; refuse preserves.
        wal_overflow_ring_clear_for_test();
        for (std::uint32_t i = 0; i < kWalOverflowRingCapacity; ++i) {
            WalOverflowRecord rec{};
            rec.mid = 30000 + i;
            rec.reason = "test:3838-inject-fill";
            CHECK(wal_overflow_ring_push(rec), "3838 AC3: prefill ok");
        }
        const auto wrap_before = wal_overflow_ring_wrap_total().load(std::memory_order_relaxed);
        const auto refuse_before =
            wal_overflow_ring_wrap_refuse_total().load(std::memory_order_relaxed);
        aura::core::wal_slo::g_wal_append_fail_slo_counters.inject_fail_remaining.store(
            5, std::memory_order_relaxed);
        for (int i = 0; i < 5; ++i) {
            const bool fail_ret = aura::core::security_event_wal::persist_security_event(
                SecurityEventKind::EffectDeny, 7, 0x3838ULL + static_cast<std::uint64_t>(i), 1, 0,
                "test:3838-inject", "inject", true, 1, 0);
            CHECK(!fail_ret, "3838 AC3: inject fail returns false");
        }
        CHECK(wal_overflow_ring_wrap_total().load(std::memory_order_relaxed) >= wrap_before + 1,
              "3838 AC3: inject wrap_total >= 1");
        CHECK(wal_overflow_ring_wrap_refuse_total().load(std::memory_order_relaxed) >=
                  refuse_before + 1,
              "3838 AC3: inject refuse_total bumps");
        CHECK(wal_overflow_find_by_mid(30000) != nullptr,
              "3838 AC3: earliest mid preserved under inject refuse");
        // AC3: require_effect denies under full (zero side effect) — #3493.
        CHECK(cs.evaluator().require_effect(kEffectMutate, "test:3838-mutate") == false,
              "3838 AC3: require_effect refuses when overflow full");

        cs.evaluator().disable_security_event_wal();
        fs::remove_all(dir);
        ::aura::config::test_unsetenv("AURA_WAL_APPEND_FAIL_CLOSED");

        // Source-cite / no-invent.
        const auto sew = read_repo_file("src/core/security_event_wal.hh");
        const auto sec = read_repo_file("src/compiler/evaluator_primitives_security.cpp");
        const auto build = read_repo_file("build.py");
        CHECK(sew.find("kWalOverflowWrapRefuseIssue = 3838") != std::string::npos,
              "3838: issue stamp");
        CHECK(sew.find("wal_append_fail_closed_active()") != std::string::npos,
              "3838: refuse gated on fail-closed");
        CHECK(sew.find("return false;") != std::string::npos, "3838: push returns false");
        CHECK(sec.find("wal-overflow-wrap-refuse-total") != std::string::npos,
              "3838 AC2: prim refuse key");
        CHECK(sec.find("overflow_wrap_evicted") != std::string::npos,
              "3838 AC2: wrap-evicted reason face");
        CHECK(build.find("check_domain_core") != std::string::npos, "3838: build.py wires linter");
        CHECK(read_repo_file("tests/compiler/test_issue_3838.cpp").empty(),
              "3838: no invent test_issue_3838.cpp");
        CHECK(read_repo_file("docs/design/3838-wal-overflow-wrap-refuse.md").empty(),
              "3838: no docs/design/3838-*");

        wal_overflow_ring_clear_for_test();
        reset_all();
    }

    // ── Issue #4520: default retention + bounded startup replay ─────
    {
        using aura::core::wal_slo::kWalDefaultMaxSegments;
        using aura::core::wal_slo::wal_max_segments_retention;
        namespace se_wal_ns = aura::core::security_event_wal;

        std::println("\n--- #4520 AC1: retention defaults on; env override intact ---");
        reset_all();
        ::aura::config::test_unsetenv("AURA_WAL_MAX_SEGMENTS");
        ::aura::config::test_unsetenv("AURA_MUTATION_AUDIT_WAL");
        CHECK(kWalDefaultMaxSegments >= 2 * aura::core::wal_slo::kWalMidLookupSegmentsProduction,
              "4520 AC1: default cap keeps ≥ 2× the #3338 production lookup window");
        CHECK(wal_max_segments_retention() == kWalDefaultMaxSegments,
              "4520 AC1: unset AURA_WAL_MAX_SEGMENTS → default cap (was 0 = no prune)");
        ::aura::config::test_setenv("AURA_WAL_MAX_SEGMENTS", "4", 1);
        CHECK(wal_max_segments_retention() == 4, "4520 AC1: env sizing override");
        ::aura::config::test_setenv("AURA_WAL_MAX_SEGMENTS", "0", 1);
        CHECK(wal_max_segments_retention() == 0, "4520 AC1: env =0 opts out (legacy unbounded)");
        ::aura::config::test_unsetenv("AURA_WAL_MAX_SEGMENTS");
        CHECK(href_posture(cs, "wal-max-segments-retention") ==
                  static_cast<std::int64_t>(kWalDefaultMaxSegments),
              "4520 AC1: posture surfaces the default cap");

        std::println("\n--- #4520 AC2: default-face rotate keeps the dir at the cap ---");
        reset_all();
        apply_production_audit_defaults();
        ::aura::config::test_unsetenv("AURA_WAL_MAX_SEGMENTS");
        const auto test_unsetenv_fresh_wal_dir_a = fresh_wal_dir("4520-rotate");
        CHECK(ev.enable_security_event_wal(test_unsetenv_fresh_wal_dir_a.string()),
              "4520 AC2: enable SE WAL");
        g_security_event_wal().set_rotate_bytes(sizeof(se_wal_ns::SecurityEventWalRecord) * 4);
        for (std::uint64_t i = 0; i < 80; ++i) {
            (void)se_wal_ns::persist_security_event(SecurityEventKind::EffectAllow, 9, 452000 + i,
                                                    1, kEffectMutate, "fill-4520", "fill", false, 3,
                                                    now_ms());
        }
        CHECK(count_wal_prefix(test_unsetenv_fresh_wal_dir_a, "security-event-") <=
                  static_cast<int>(kWalDefaultMaxSegments),
              "4520 AC2: default retention keeps disk SE segments ≤ cap");
        CHECK(snapshot_security_event_wal_stats().segment_prune_total >= 1,
              "4520 AC2: security_event_wal_segment_prune_total bumps by default");
        ev.disable_security_event_wal();
        g_security_event_wal().set_rotate_bytes(se_wal_ns::kDefaultRotateBytes);
        fs::remove_all(test_unsetenv_fresh_wal_dir_a);

        std::println("\n--- #4520 AC3: mutation audit writer default prune (lockstep) ---");
        reset_all();
        apply_production_audit_defaults();
        ::aura::config::test_unsetenv("AURA_WAL_MAX_SEGMENTS");
        const auto test_unsetenv_fresh_wal_dir_b = fresh_wal_dir("4520-mut");
        CHECK(ev.enable_mutation_audit_wal(test_unsetenv_fresh_wal_dir_b.string()),
              "4520 AC3: enable mutation WAL");
        g_mutation_audit_wal().set_rotate_bytes(sizeof(AuditWalRecord) * 4);
        for (int i = 0; i < 80; ++i) {
            AuditWalRecord for_auditwalrecord_rec{};
            for_auditwalrecord_rec.seq = static_cast<std::uint64_t>(i + 1);
            for_auditwalrecord_rec.tenant_id = 7;
            (void)g_mutation_audit_wal().append(for_auditwalrecord_rec);
        }
        CHECK(count_wal_prefix(test_unsetenv_fresh_wal_dir_b, "audit-") <=
                  static_cast<int>(kWalDefaultMaxSegments),
              "4520 AC3: disk audit segments ≤ default cap");
        CHECK(snapshot_audit_wal_stats().segment_prune_total >= 1,
              "4520 AC3: audit_wal_segment_prune_total bumps by default");
        ev.disable_mutation_audit_wal();
        g_mutation_audit_wal().set_rotate_bytes(aura::core::audit_wal::kDefaultRotateBytes);
        fs::remove_all(test_unsetenv_fresh_wal_dir_b);

        std::println("\n--- #4520 AC4: bounded startup replay + upgrade prune ---");
        reset_all();
        ::aura::config::test_unsetenv("AURA_WAL_MAX_SEGMENTS");
        const auto replay_wal_dir = fresh_wal_dir("4520-replay");
        // Legacy oversized dir: 2000 synthetic segments × 8 records
        // (16000 records ≫ kSecurityEventRingSize). Replay must collect
        // ONLY the newest ring-size window and the first enable must
        // prune the dir to the cap instead of fully scanning it.
        constexpr std::uint32_t kLegacySegments = 2000;
        constexpr std::uint64_t kRecsPerSeg = 8;
        for (std::uint32_t s = 0; s < kLegacySegments; ++s) {
            const auto p =
                replay_wal_dir / (std::string("security-event-") + std::to_string(s) + ".wal");
            std::FILE* f = std::fopen(p.c_str(), "wb");
            CHECK(f != nullptr, "4520 AC4: seed segment file");
            if (!f)
                continue;
            std::fwrite(se_wal_ns::kSecurityEventWalMagic, 1, 8, f);
            const std::uint32_t wal_version = se_wal_ns::kSecurityEventWalVersion;
            std::fwrite(&wal_version, sizeof(wal_version), 1, f);
            for (std::uint64_t r = 0; r < kRecsPerSeg; ++r) {
                se_wal_ns::SecurityEventWalRecord for_auditwalrecord_rec{};
                for_auditwalrecord_rec.seq = static_cast<std::uint64_t>(s) * kRecsPerSeg + r + 1;
                for_auditwalrecord_rec.mutation_id = 0x452000000000ull + for_auditwalrecord_rec.seq;
                for_auditwalrecord_rec.kind =
                    static_cast<std::uint8_t>(SecurityEventKind::EffectAllow);
                std::memcpy(for_auditwalrecord_rec.op, "legacy-4520", 11);
                std::memcpy(for_auditwalrecord_rec.reason, "upgrade", 7);
                std::fwrite(&for_auditwalrecord_rec, 1, sizeof(for_auditwalrecord_rec), f);
            }
            std::fclose(f);
        }
        CHECK(count_wal_prefix(replay_wal_dir, "security-event-") ==
                  static_cast<int>(kLegacySegments),
              "4520 AC4: legacy oversized dir seeded");
        std::vector<se_wal_ns::SecurityEventWalRecord> replayed_records;
        CHECK(se_wal_ns::g_security_event_wal().enable(replay_wal_dir.string(), &replayed_records,
                                                       kSecurityEventRingSize),
              "4520 AC4: enable on legacy oversized dir");
        CHECK(replayed_records.size() == kSecurityEventRingSize,
              "4520 AC4: replay collects exactly the newest ring-size window");
        const auto newest_seq = replayed_records.back().seq;
        CHECK(newest_seq == static_cast<std::uint64_t>(kLegacySegments) * kRecsPerSeg,
              "4520 AC4: newest record replayed last (oldest→newest order)");
        CHECK(replayed_records.front().seq == newest_seq - kSecurityEventRingSize + 1,
              "4520 AC4: walk stops once ring-size records are collected");
        CHECK(count_wal_prefix(replay_wal_dir, "security-event-") <=
                  static_cast<int>(kWalDefaultMaxSegments),
              "4520 AC4: oversized legacy dir pruned to cap on first enable (upgrade path)");
        CHECK(snapshot_security_event_wal_stats().segment_prune_total >=
                  static_cast<std::int64_t>(kLegacySegments - kWalDefaultMaxSegments),
              "4520 AC4: prune counter counts the upgrade deletions");
        // Newest ring records still hydrate (#3460 replay semantics stay).
        se_wal_ns::hydrate_security_event_ring_from_wal_replay(replayed_records);
        CHECK(find_se_by_mid(0x452000000000ull + newest_seq) != nullptr,
              "4520 AC4: newest legacy record hydrates into the SE ring");
        g_security_event_wal().disable();
        fs::remove_all(replay_wal_dir);
        ::aura::config::test_unsetenv("AURA_WAL_MAX_SEGMENTS");
        reset_all();
    }

    // ── #4660: replay-window truncation marker (additive observability) ──
    // Post-restart forensics must be able to tell "ring-miss = the replay
    // window truncated" apart from "no such record". enable() records the
    // cap-hit-with-older-records fact; the stats surfaces expose it as
    // wal-replay-window-truncated (posture) / se-replay-window-truncated
    // (audit-wal-stats) +
    // schema-se-replay-window-truncated-compat/signature-se-replay-window-truncated-compat
    // companions. No existing key renamed; replay policy / ring size / retention unchanged.
    {
        namespace se_wal_ns = aura::core::security_event_wal;
        std::println("\n--- #4660 AC1: >1024 records across segments → truncated=1 ---");
        reset_all();
        const auto dir_a = fresh_wal_dir("4660-trunc-segs");
        CHECK(ev.enable_security_event_wal(dir_a.string()), "4660 AC1: enable SE WAL");
        // ~256 records per segment → 5 segments for 1280 records; default
        // retention (16 segments) keeps all of them, so the replay cap
        // (1024) stops the scan with the oldest segment still unread.
        g_security_event_wal().set_rotate_bytes(sizeof(se_wal_ns::SecurityEventWalRecord) * 256);
        const auto ts_a = now_ms();
        for (std::uint64_t i = 0; i < kSecurityEventRingSize + 256; ++i) {
            CHECK(se_wal_ns::persist_security_event(
                      SecurityEventKind::EffectDeny, 7, 4660000 + i, 21, kEffectMutate, "test:4660",
                      "ac1-trunc-deny", /*denied=*/true, /*fiber=*/i + 1, ts_a),
                  std::format("4660 AC1: persist #{}", i));
        }
        CHECK(count_wal_prefix(dir_a, "security-event-") >= 5,
              "4660 AC1: records span multiple segments");
        ev.disable_security_event_wal();
        reset_security_event_ring_for_test();
        CHECK(ev.enable_security_event_wal(dir_a.string()), "4660 AC1: re-enable (replay)");
        auto& ring_b = g_security_event_ring();
        const auto seq_a = ring_b.seq.load(std::memory_order_relaxed);
        CHECK(seq_a == kSecurityEventRingSize, "4660 AC1: replay capped at ring size");
        CHECK(snapshot_security_event_wal_stats().replay_truncated == 1,
              "4660 AC1: snapshot replay_truncated=1 (segments unread)");
        CHECK(href_posture(cs, "wal-replay-window-truncated") == 1,
              "4660 AC1: wal-replay-window-truncated=1 via query:security-posture");
        CHECK(href_posture(cs, "schema-se-replay-window-truncated-compat") == 4660 &&
                  href_posture(cs, "signature-se-replay-window-truncated-compat") == 4660,
              "4660 AC1: schema/issue companions on posture");
        CHECK(href_wal_stats(cs, "se-replay-window-truncated") == 1,
              "4660 AC1: se-replay-window-truncated=1 via query:audit-wal-stats");
        CHECK(href_wal_stats(cs, "schema-se-replay-window-truncated-compat") == 4660 &&
                  href_wal_stats(cs, "signature-se-replay-window-truncated-compat") == 4660,
              "4660 AC1: schema/issue companions on audit-wal-stats");
        // The oldest written mid is outside the replayed window (ring-miss),
        // and with the WAL enabled the decision fold suggests the durable
        // path (forensic-source=3) instead of a silent miss.
        bool oldest_in_ring = false;
        for (std::uint64_t s2 = 0; s2 < seq_a; ++s2) {
            if (ring_b.ring[s2 % kSecurityEventRingSize].mutation_id == 4660000)
                oldest_in_ring = true;
        }
        CHECK(!oldest_in_ring, "4660 AC1: oldest mid fell out of the replay window");
        CHECK(href_evol_int(cs, 4660000, "se-mid-miss") == 1,
              "4660 AC1: old mid reports se-mid-miss=1");
        CHECK(href_evol_int(cs, 4660000, "forensic-source") == 3,
              "4660 AC1: durable path suggested (forensic-source=3)");
        ev.disable_security_event_wal();
        g_security_event_wal().set_rotate_bytes(se_wal_ns::kDefaultRotateBytes);
        fs::remove_all(dir_a);
        reset_all();

        std::println("\n--- #4660 AC2: <1024 records → truncated=0 ---");
        const auto dir_b = fresh_wal_dir("4660-full");
        CHECK(ev.enable_security_event_wal(dir_b.string()), "4660 AC2: enable SE WAL");
        for (std::uint64_t i = 0; i < 5; ++i) {
            CHECK(se_wal_ns::persist_security_event(SecurityEventKind::EffectDeny, 7, 4669000 + i,
                                                    21, kEffectMutate, "test:4660", "ac2-full-deny",
                                                    /*denied=*/true, /*fiber=*/i + 1, ts_a),
                  std::format("4660 AC2: persist #{}", i));
        }
        ev.disable_security_event_wal();
        reset_security_event_ring_for_test();
        CHECK(ev.enable_security_event_wal(dir_b.string()), "4660 AC2: re-enable (replay)");
        CHECK(g_security_event_ring().seq.load(std::memory_order_relaxed) == 5,
              "4660 AC2: all 5 records replayed");
        CHECK(snapshot_security_event_wal_stats().replay_truncated == 0,
              "4660 AC2: snapshot replay_truncated=0 under the cap");
        CHECK(href_posture(cs, "wal-replay-window-truncated") == 0,
              "4660 AC2: wal-replay-window-truncated=0");
        CHECK(href_wal_stats(cs, "se-replay-window-truncated") == 0,
              "4660 AC2: se-replay-window-truncated=0");
        ev.disable_security_event_wal();
        fs::remove_all(dir_b);
        reset_all();

        std::println("\n--- #4660 AC3: single-segment cap drop → truncated=1 ---");
        // Default rotate (1 MiB) keeps every record in one segment; the cap
        // resize drops the oldest tail inside that segment — the window
        // still did not reach the oldest record on disk.
        const auto println_fresh_wal_dir_c = fresh_wal_dir("4660-trunc-seg0");
        CHECK(ev.enable_security_event_wal(println_fresh_wal_dir_c.string()),
              "4660 AC3: enable SE WAL");
        for (std::uint64_t i = 0; i < kSecurityEventRingSize + 8; ++i) {
            (void)se_wal_ns::persist_security_event(SecurityEventKind::EffectDeny, 7, 4670000 + i,
                                                    21, kEffectMutate, "test:4660",
                                                    "ac3-resize-deny", /*denied=*/true,
                                                    /*fiber=*/i + 1, ts_a);
        }
        CHECK(count_wal_prefix(println_fresh_wal_dir_c, "security-event-") == 1,
              "4660 AC3: records stayed in one segment");
        ev.disable_security_event_wal();
        reset_security_event_ring_for_test();
        CHECK(ev.enable_security_event_wal(println_fresh_wal_dir_c.string()),
              "4660 AC3: re-enable (replay)");
        CHECK(g_security_event_ring().seq.load(std::memory_order_relaxed) == kSecurityEventRingSize,
              "4660 AC3: replay capped at ring size");
        CHECK(snapshot_security_event_wal_stats().replay_truncated == 1,
              "4660 AC3: snapshot replay_truncated=1 (records dropped by resize)");
        ev.disable_security_event_wal();
        fs::remove_all(println_fresh_wal_dir_c);
        reset_all();

        std::println("\n--- #4660 AC4: Soft / WAL-off → marker 0, no rename ---");
        CHECK(snapshot_security_event_wal_stats().replay_truncated == 0,
              "4660 AC4: WAL-off replay_truncated stays 0");
        CHECK(href_posture(cs, "wal-replay-window-truncated") == 0,
              "4660 AC4: wal-replay-window-truncated=0 with WAL off");
        CHECK(href_posture(cs, "wal-replay-count") >= 0,
              "4660 AC4: wal-replay-count key unchanged (no rename)");
        CHECK(href_wal_stats(cs, "replay-count") >= 0,
              "4660 AC4: replay-count key unchanged (no rename)");
    }

    std::println("\n=== Results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_security_event_wal_replay();
}
#endif
