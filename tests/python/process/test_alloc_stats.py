"""Issue #5636: allocation statistics that track process RSS."""

from __future__ import annotations

import unittest

PROCESS_THEME = "alloc-stats"
PROCESS_TIER = "fast"
# CI runs this file beside three other process files. Measured on the CI
# runner (x86_64, release binary): 161.7 s unloaded at 95edc5f03, and the
# 300 s budget still lost at 20493d423 on a loaded runner (rc=124,
# cross-mode). This theme is dominated by GC pause probes that retry three
# times, so a slow runner multiplies rather than adds: keep 2x headroom
# over the worst observed run. Job budget is 50 min; the job runs ~20 min.
PROCESS_TIMEOUT = 600
PARTS = (
    "alloc_stats",
    "gc_blocked_wait",
    "gc_sticky_minor_live",
    "error_store_reclaim",
    "fiber_reclaim_rss",
    "soak_gate",
)
CASES = (
    (5636, "default cli reads arena and alloc stats", "alloc_stats.AllocStats.test_default_cli_reads_stats"),
    (
        5636,
        "std load capacity within 10 percent of rss",
        "alloc_stats.AllocStats.test_capacity_tracks_rss_after_std_load",
    ),
    (5636, "ast arena grows", "alloc_stats.AllocStats.test_ast_arena_grows"),
    (5636, "flat ast grows", "alloc_stats.AllocStats.test_flat_ast_grows"),
    (5636, "pcv grows", "alloc_stats.AllocStats.test_pcv_grows"),
    (5636, "ir slab grows", "alloc_stats.AllocStats.test_ir_grows"),
    (5636, "pairs grow", "alloc_stats.AllocStats.test_pairs_grow"),
    (5636, "cells grow", "alloc_stats.AllocStats.test_cells_grow"),
    (
        6039,
        "cells and env frames expose live and high water",
        "alloc_stats.AllocStats.test_cells_and_env_frames_expose_live_and_high_water",
    ),
    (
        6039,
        "soak gate distinguishes bounded high water from live leak",
        "soak_gate.MixedSoakGate.test_bounded_high_water_step_is_context",
    ),
    (
        6039,
        "soak gate flags sustained high water growth",
        "soak_gate.MixedSoakGate.test_sustained_high_water_growth_fails",
    ),
    (
        6039,
        "soak gate flags retained live cells and env frames",
        "soak_gate.MixedSoakGate.test_retained_cells_and_env_frames_fail_gate",
    ),
    (
        6044,
        "soak records request quality and reports it",
        "soak_gate.RequestMetrics6044.test_normal_soak_records_request_quality_and_report",
    ),
    (
        6044,
        "soak delay fault raises latency p99",
        "soak_gate.RequestMetrics6044.test_delay_fault_raises_latency_p99_and_report",
    ),
    (
        6044,
        "soak drop fault counts request errors",
        "soak_gate.RequestMetrics6044.test_drop_fault_counts_server_and_client_errors",
    ),
    (5636, "strings grow", "alloc_stats.AllocStats.test_strings_grow"),
    (5636, "fiber nursery grows", "alloc_stats.AllocStats.test_fiber_grows"),
    (5636, "name res grows", "alloc_stats.AllocStats.test_name_res_grows"),
    (5713, "gc pause trace jsonl and metrics", "alloc_stats.AllocStats.test_gc_pause_trace_jsonl_and_metrics"),
    (
        5713,
        "gc pause trace off and baseline schema",
        "alloc_stats.AllocStats.test_gc_pause_trace_off_and_baseline_schema",
    ),
    (
        5720,
        "perf metrics hdr pause matches external trace",
        "alloc_stats.AllocStats.test_perf_metrics_hdr_pause_matches_external_trace",
    ),
    (
        5720,
        "perf metrics alloc by type and callsite sampling",
        "alloc_stats.AllocStats.test_perf_metrics_alloc_by_type_and_callsite_sampling",
    ),
    (
        5720,
        "perf metrics fiber blocking and prometheus endpoint",
        "alloc_stats.AllocStats.test_perf_metrics_fiber_blocking_and_prometheus_endpoint",
    ),
    (
        5714,
        "request arena escape promotion and poison",
        "alloc_stats.AllocStats.test_request_arena_escape_promotion_and_poison",
    ),
    (
        5714,
        "request arena three way diff and s2 pause reduction",
        "alloc_stats.AllocStats.test_request_arena_three_way_diff_and_s2_pause_reduction",
    ),
    (
        5722,
        "json-parse temporaries do not promote inside the arena",
        "alloc_stats.AllocStats.test_json_parse_does_not_promote_arena_temporaries",
    ),
    (
        5715,
        "incremental gc satb mutation correctness",
        "alloc_stats.AllocStats.test_incremental_gc_satb_mutation_correctness",
    ),
    (
        5736,
        "barrier word keeps arena promotion and satb",
        "alloc_stats.AllocStats.test_barrier_word_arena_and_satb_together",
    ),
    (
        5715,
        "incremental gc large live pause budget",
        "alloc_stats.AllocStats.test_incremental_gc_large_live_pause_budget",
    ),
    (
        5737,
        "precise scan nopointers vectors and hash accounting",
        "alloc_stats.AllocStats.test_precise_scan_nopointers_vectors_and_hash_accounting",
    ),
    (
        5737,
        "precise scan three object classes four mode parity",
        "alloc_stats.AllocStats.test_precise_scan_three_object_classes_four_mode_parity",
    ),
    (
        5739,
        "gc pacer cpu budget and burst recovery",
        "alloc_stats.AllocStats.test_gc_pacer_cpu_budget_and_burst_recovery",
    ),
    (
        5739,
        "scheduler cooperative gc yield idle and heartbeat",
        "alloc_stats.AllocStats.test_scheduler_cooperative_gc_yield_idle_and_heartbeat",
    ),
    (
        5738,
        "region heap spike rss return and fragmentation",
        "alloc_stats.AllocStats.test_region_heap_spike_rss_return_and_fragmentation",
    ),
    (
        5738,
        "region heap four mode parity",
        "alloc_stats.AllocStats.test_region_heap_four_mode_parity",
    ),
    (
        5735,
        "escape analysis dump ir aot zero heap and parity",
        "alloc_stats.AllocStats.test_escape_analysis_dump_ir_aot_zero_heap_and_parity",
    ),
    (
        5735,
        "escape analysis s2 shared heap drop and site feedback",
        "alloc_stats.AllocStats.test_escape_analysis_s2_shared_heap_drop_and_site_feedback",
    ),
    (
        5736,
        "verify stays quiet on a clean arena write",
        "alloc_stats.Issue5736WriteBarrierTests.test_barrier_flag_word_clean_verify_run",
    ),
    (
        5736,
        "verify reports an injected missed promotion",
        "alloc_stats.Issue5736WriteBarrierTests.test_verify_reports_injected_missed_promotion",
    ),
    (
        5742,
        "default heap budget matches the host limit",
        "alloc_stats.Issue5742HeapBudgetTests.test_default_budget_matches_host_limit",
    ),
    (
        5742,
        "AURA_HEAP_MAX sets limit and budget",
        "alloc_stats.Issue5742HeapBudgetTests.test_heap_max_override_sets_limit_and_budget",
    ),
    (
        5742,
        "heap budget overflow is a catchable error",
        "alloc_stats.Issue5742HeapBudgetTests.test_budget_exceeded_is_a_catchable_error",
    ),
    (
        5742,
        "--heap-max sets the heap budget",
        "alloc_stats.Issue5742HeapBudgetTests.test_heap_max_cli_flag_sets_the_budget",
    ),
    (
        5744,
        "sticky counters split old and new pairs",
        "alloc_stats.Issue5744StickyEvalTests.test_counters_split_old_and_new",
    ),
    (
        5744,
        "sticky counters stay zero without the switch",
        "alloc_stats.Issue5744StickyEvalTests.test_counters_are_zero_without_switch",
    ),
    (
        5744,
        "sticky minor GC skips old marks and reclaims young pairs",
        "alloc_stats.Issue5744StickyEvalTests.test_minor_gc_skips_old_marks_and_reclaims_young",
    ),
    (
        5744,
        "sticky card barrier preserves old-to-new writes across all mutable containers",
        "alloc_stats.Issue5744StickyEvalTests.test_cross_gen_card_barrier_preserves_old_to_new_writes",
    ),
    (
        5744,
        "sticky periodic full GC reclaims dead old objects",
        "alloc_stats.Issue5744StickyEvalTests.test_periodic_full_gc_reclaims_dead_old_objects",
    ),
    (
        5923,
        "remark root snapshot is one-shot under a small slice",
        "alloc_stats.Issue5740TlabAndParallelMarkTests.test_remark_root_snapshot_is_one_shot",
    ),
    (
        5740,
        "pair tlab multifiber stress and kill switch",
        "alloc_stats.Issue5740TlabAndParallelMarkTests.test_pair_tlab_multifiber_stress_and_kill_switch",
    ),
    (
        5740,
        "satb overflow fallback preserves live graph",
        "alloc_stats.Issue5740TlabAndParallelMarkTests.test_satb_overflow_fallback_preserves_live_graph",
    ),
    (
        5740,
        "work packet parallel mark large heap",
        "alloc_stats.Issue5740TlabAndParallelMarkTests.test_work_packet_parallel_mark_large_heap",
    ),
    (
        6079,
        "request arena release/reuse and promotion survive incremental GC",
        "alloc_stats.Issue5740TlabAndParallelMarkTests.test_request_arena_inc_gc_promote_and_reuse_6079",
    ),
    (
        5920,
        "blocked wait uses bounded incremental slices",
        "gc_blocked_wait.GcBlockedWait5920.test_blocked_wait_uses_bounded_incremental_slices",
    ),
    (
        6123,
        "short GC slices keep live boxed flonums and hash keys in sticky minor cycles",
        "gc_sticky_minor_live.StickyMinorLiveObjects.test_short_slices_keep_live_floats_and_keys",
    ),
    (
        6123,
        "short GC slices without JIT keep live boxed flonums and hash keys",
        "gc_sticky_minor_live.StickyMinorLiveObjects.test_short_slices_without_jit_keep_live_floats_and_keys",
    ),
    (
        5924,
        "dead error causes are reclaimed and slots reused",
        "error_store_reclaim.ErrorStore5924.test_cumulative_errors_reuse_slots",
    ),
    (
        5924,
        "raise payloads survive error slot reclamation",
        "error_store_reclaim.ErrorStore5924.test_raise_payloads_survive_all_collectors",
    ),
    (
        5924,
        "causes past the old store cap stay correct",
        "error_store_reclaim.ErrorStore5924.test_causes_survive_past_reclaimed_slots",
    ),
    (
        5924,
        "reclaim off keeps error causes correct",
        "error_store_reclaim.ErrorStore5924.test_reclaim_off_keeps_causes_correct",
    ),
    (
        5924,
        "non incremental collector sweeps error slots",
        "error_store_reclaim.ErrorStore5924.test_non_incremental_collector_also_sweeps",
    ),
    (
        5924,
        "concurrent errors keep their payload",
        "error_store_reclaim.ErrorStore5924.test_concurrent_errors_keep_their_payload",
    ),
    (
        5925,
        "plain waiter reclaims during fiber allocations",
        "fiber_reclaim_rss.FiberReclaimRss5925.test_plain_waiter_reclaims_during_fiber_allocations",
    ),
    (
        5928,
        "concurrent codec decodes do not starve GC",
        "fiber_reclaim_rss.CodecInflightRss5928.test_concurrent_codec_decodes_do_not_starve_gc",
    ),
    (
        6001,
        "channel vector send while fibers mint vectors",
        "fiber_reclaim_rss.ConcurrentVectorHeapReads6001.test_channel_vector_send_while_fibers_mint_vectors",
    ),
    (
        5987,
        "thread fiber hash and string isolated under churn",
        "fiber_reclaim_rss.ThreadFiberHashIntegrity5987.test_thread_fiber_hash_and_string_isolated_under_churn",
    ),
    (
        5925,
        "scheduler backend reclaims during fiber run",
        "fiber_reclaim_rss.FiberReclaimScheduler5925.test_scheduler_backend_reclaims_during_fiber_run",
    ),
    (
        6086,
        "GC pause histogram and cycle metrics match offline trace",
        "alloc_stats.Issue6086GcObservabilityTests.test_histogram_and_cycle_metrics_match_offline_trace",
    ),
    (
        6087,
        "concurrent deferred sweep bounded batches and reuse",
        "alloc_stats.Issue6087DeferredSweepTests.test_concurrent_deferred_sweep_bounded_batches_and_reuse",
    ),
    (
        6094,
        "spaced light path rebind stays fast under default moving config",
        "alloc_stats.Issue6094MovingDensifyDecoupleTests.test_spaced_light_path_rebind_stays_fast_under_default_moving_config",
    ),
    (
        6089,
        "idle parked fibers skip and reuse roots with verify parity",
        "alloc_stats.Issue6089RootScanDedupTests.test_idle_parked_fibers_skip_and_reuse_roots_with_verify_parity",
    ),
    (
        6088,
        "sticky generational gc default-on, dedup jit cards, and fallback",
        "alloc_stats.Issue6088StickyDefaultTests.test_default_on_dedup_jit_cards_and_fallback",
    ),
    (
        6090,
        "sampled allocation-site lifetime profile and arena/shared routing",
        "alloc_stats.Issue6090AllocSiteProfileTests.test_site_profile_routes_short_to_arena_and_long_to_shared_heap",
    ),
    (
        6091,
        "SLO-driven adaptive GC pacer default-on metrics and fallback switch",
        "alloc_stats.Issue6091SloAdaptivePacerTests.test_slo_pacer_default_on_and_fallback_switch",
    ),
    (
        6095,
        "GlobalAllocGuard literal intern bypasses arena-owned fiber slab & arena-off no-hang",
        "alloc_stats.Issue6095RequestArenaStringLiteralTests.test_fiber_slab_literal_intern_and_arena_off_6095",
    ),
)


def load_tests(loader, tests, pattern):
    import importlib

    suite = unittest.TestSuite()
    for _issue, _title, spec in CASES:
        bits = spec.split(".")
        mod = importlib.import_module(bits[0])
        suite.addTest(getattr(mod, bits[1])(bits[2]))
    return suite


if __name__ == "__main__":
    # Verbose: the runner streams finished lines, so a timeout leaves the
    # in-progress test name in the log instead of a lost run of dots.
    unittest.main(verbosity=2)
