# AURA_* 开关分级(#6139)

由 `python3 scripts/tools/audit_runtime_switches.py` 从
`src/core/runtime_config_table.inc` 生成。生产构建可通过
`aura::config::tier(Key)` 读取分级;设置 `TestOnly` 开关时发出一次性告警。

- 总数: **264**
- 分级: **Diagnostic=26**, **Production=216**, **TestOnly=22**

分级口径:
- **Production**: 生产可调(资源/调度/安全/兼容性),默认生产配置即生产路径。
- **Diagnostic**: 诊断/观测开关,默认关闭;不改变默认路径语义。
- **TestOnly**: 仅测试/故障注入开关;生产构建告警并建议忽略。

| Key | 类型 | 分级 | 说明 |
| --- | --- | --- | --- |
| `AURA_ADAPTIVE_THR` | Integer | Production | Adaptive backoff threshold used by IR cache purity checks. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_ADT_GOAL_TABLE_CAP` | Size | Production | Cap on the ADT goal table size in the type checker. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_AGENT_MAX_NO_YIELD_MS` | Duration | Production | Longest an agent may run without yielding before the scheduler intervenes. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_AGENT_SCOPE_CONCURRENT_ABORT` | Flag | Production | Abort an agent scope on concurrent overlapping mutation. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_ALLOC_SAMPLE_RATE` | Integer | Diagnostic | Sample 1 out of N heap allocations with Aura call-site attribution (0=off, #5720). (诊断/观测开关;可安全保留,默认关闭且不得改变默认路径语义) |
| `AURA_ALLOW_AOS_BRIDGE` | Flag | Production | Allow the array-of-structs (AoS) bridge in IR SoA lowering. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_ALLOW_DURABLE_STICKY` | Flag | Production | Allow durable sticky capability grants to survive reload. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_ALLOW_SOFT_TYPE_GATE` | Flag | Production | Allow Soft (non-aborting) post-mutate type gate results. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_AOT_CROSS_EVAL_SID_HARD` | Flag | Production | Hard-fail AOT emit when the cross-eval stable id changes. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_AOT_FORCE_ENV_LINEAR_SUFFIX` | Flag | TestOnly | Force the linear suffix in AOT env frames. (仅测试/诊断注入开关;生产构建不得依赖其语义,设置时给出告警) |
| `AURA_AOT_HOT_UPDATE_HEALTH_BUDGET_BP` | Integer | Production | Failure budget (basis points) for AOT hot-update health. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_AOT_RELOAD_AUTO_RETRY` | Flag | Production | Automatically retry a failed AOT reload. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_ARENA_MOVING_COMPACT` | Flag | Production | Enable moving compaction for the general arena. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_ARENA_POISON` | Flag | Diagnostic | Poison freed request-arena memory on pop for use-after-free detection (#5714). (诊断/观测开关;可安全保留,默认关闭且不得改变默认路径语义) |
| `AURA_AUDIT_GAP_WARN` | Flag | Production | Warn on audit WAL gap instead of failing closed. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_BIN` | Path | Production | Absolute path of the running aura binary; seeded by the launcher for child shells. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_BLAME_COMMIT_REQUIRE` | Flag | Production | Require a commit record before blame completes. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_BLAME_SOFT_ESCALATE` | Flag | Production | Escalate Soft blame findings to hard failures. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_BRIDGE_EPOCH_LEGACY_TRUST` | Flag | Production | Trust the legacy bridge epoch source for compatibility. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_BUILD_TYPE` | Text | Production | Build type string embedded by the build (informational). (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_CALL_SLOTS` | Integer | Production | Call slot count override for the evaluator frame. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_CASTOP_DENSITY_BUDGET_BP` | Integer | Production | Cast-op density budget in basis points. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_CASTOP_DENSITY_HARD` | Flag | Production | Make cast-op density overruns hard failures. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_CASTOP_DENSITY_STREAK_GATE` | Integer | Production | Streak length that tripping the cast-op density gate requires. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_CHAOS_SOAK_HARD_GATE` | Flag | TestOnly | Arm the chaos soak hard gate. (仅测试/诊断注入开关;生产构建不得依赖其语义,设置时给出告警) |
| `AURA_COERCION_DUAL_REQUIRE` | Flag | Production | Require both coercion evidence channels before accepting a coerced value. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_COERCION_EVIDENCE_LOSS_BP` | Integer | Production | Allowed coercion evidence loss in basis points. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_COERCION_PROVENANCE_REJECT` | Flag | Production | Reject values whose coercion provenance is missing. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_COERCION_PROV_SLO_BP` | Integer | Production | Coercion provenance SLO in basis points. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_COERCION_SAMPLED_INCOMPLETE_INSERT` | Flag | Diagnostic | Allow sampled incomplete coercion inserts (test/diagnostic). (诊断/观测开关;可安全保留,默认关闭且不得改变默认路径语义) |
| `AURA_COMMERCIAL_TENANT` | Flag | Production | Enable the commercial tenant hardening profile. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_COMPOSITE_EMPTY_CS_HARD` | Flag | Production | Hard-fail composite values with an empty capture set. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_COMPOSITE_LOG_FORCES_PARTIAL` | Flag | Diagnostic | Force partial composite logging. (诊断/观测开关;可安全保留,默认关闭且不得改变默认路径语义) |
| `AURA_COMPOSITE_REQUIRED_REJECT_OVER_INFER` | Flag | Production | Reject composite inference beyond the required set. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_CONTRACTS_HOT_MODE` | Flag | Production | Enable hot-mode C++26 contract checking. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_COVERAGE_VERIFY_MIN_DIRTY` | Integer | Diagnostic | Minimum dirty-unit count before coverage verification runs. (诊断/观测开关;可安全保留,默认关闭且不得改变默认路径语义) |
| `AURA_CROSS_COW_SOFT_MIGRATE` | Flag | Production | Allow Soft cross-fiber copy-on-write migration. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_CROSS_COW_SOFT_MIGRATE_MAX_DRIFT` | Integer | Production | Maximum drift tolerated for Soft cross-COW migration. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_CROSS_EVAL_EPOCH_THROTTLE` | Flag | Production | Throttle epoch bumps across evaluations. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_CROSS_EVAL_HARD_OWNER_SCOPED` | Flag | Production | Scope cross-eval hard failures to the owning fiber. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_DEFERRED_REEMIT_DEADLINE_MS` | Duration | Production | Deadline for deferred reemit work. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_DEFINE_INDEX_CHECK` | Flag | Diagnostic | Check define lookup indexes after insertion. (诊断/观测开关;可安全保留,默认关闭且不得改变默认路径语义) |
| `AURA_DEFINE_LOOKUP_INDEX` | Flag | Production | Enable the define lookup index. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_DEFINE_TAG_INDEX` | Flag | Production | Enable the define tag index. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_DELTA_TRUNCATE_STREAK_FULL` | Flag | Production | Require a full truncate streak delta. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_DENSIFY_CONTRACT` | Flag | Production | Enable densify contract assertions. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_DENY_STORM_THRESHOLD` | Integer | Production | Deny count that classifies as a deny storm; 0 disables. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_DEOPT_TRACE` | Flag | Diagnostic | Trace deoptimization decisions. (诊断/观测开关;可安全保留,默认关闭且不得改变默认路径语义) |
| `AURA_DIRTY_LEGACY_TREE_WALK` | Flag | Production | Use the legacy dirty-tree walk instead of the indexed path. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_EPOCH_INVARIANT` | Integer | Production | Post-bump epoch invariant mode: 0 off, 1 soft, 2 hard. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_EPOCH_INVARIANT_PERIOD_MS` | Duration | Production | Period between epoch invariant checks. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_EPOCH_INVARIANT_SOFT_FUSE_K` | Integer | Production | Soft-fuse multiplier for the epoch invariant. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_EVAL_CURRENT_JIT_INCREMENTAL` | Flag | Production | Use incremental JIT for eval:current. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_EVAL_DEBUG` | Flag | Diagnostic | Dump evaluator debug traces. (诊断/观测开关;可安全保留,默认关闭且不得改变默认路径语义) |
| `AURA_EVAL_GRANT` | Text | Production | Capability grant list applied to the evaluation. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_EVO_LOG` | Path | Diagnostic | Evolution log path used by aura evo. (诊断/观测开关;可安全保留,默认关闭且不得改变默认路径语义) |
| `AURA_EVO_RING` | Size | Production | In-process evolution trace: records kept before the oldest is dropped (0 = off; #5251). (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_EVO_RUN` | Text | Production | Evolution run id selected for aura evo commands. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_ESCAPE` | Text | Production | Enable compile-time 3-tier escape analysis (NoEscape/FiberLocal/Escape) and allocation-site feedback (0/off disables; #5735). (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_ESCAPE_PROFILE` | Text | Diagnostic | Enable sampled allocation-site lifetime profiling and arena/shared-heap routing (0/off disables; #6090). (诊断/观测开关;可安全保留,默认关闭且不得改变默认路径语义) |
| `AURA_FORCE_FIBER_SAFEPOINT_ON_ORPHAN` | Flag | TestOnly | Force a safepoint when an orphan fiber is detected. (仅测试/诊断注入开关;生产构建不得依赖其语义,设置时给出告警) |
| `AURA_FORCE_HATCH` | Flag | TestOnly | Force hatch (forced deopt) handling. (仅测试/诊断注入开关;生产构建不得依赖其语义,设置时给出告警) |
| `AURA_FORCE_IR` | Flag | TestOnly | Force the IR pipeline instead of the tree walker. (仅测试/诊断注入开关;生产构建不得依赖其语义,设置时给出告警) |
| `AURA_FORCE_JIT_REPROMOTE_ONLY_COVERED` | Flag | TestOnly | Only repromote JIT code that is fully covered. (仅测试/诊断注入开关;生产构建不得依赖其语义,设置时给出告警) |
| `AURA_FRAME_BUDGET_US` | Duration | Production | Evaluator frame budget in microseconds. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_FULL_PRIMITIVES` | Flag | Production | Expose the full primitive set (otherwise reduced). (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_GC_CONCURRENT` | Text | Production | Compatibility alias for AURA_GC_PARALLEL_MARK: work-packet PARALLEL marking on large heaps (#5740; 0 forces single-thread incremental). It is not concurrent with the mutator. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_GC_PARALLEL_MARK` | Text | Production | Enable work-packet PARALLEL marking (several GC worker threads mark at once; #5740). 0 forces single-thread incremental. Supersedes AURA_GC_CONCURRENT, which remains as an alias (#5931). (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_GC_DEFER_MAX_ARMED` | Size | Production | Maximum armed GC-defer slots. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_GC_DEFER_OVERFLOW_POLICY` | Text | Production | Action when the GC defer table overflows: drop\\|fail\\|grow. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_GC_GATE_DRAIN_NOWAIT` | Flag | Production | Do not wait for the GC gate to drain. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_GC_INCREMENTAL` | Text | Production | Enable incremental tri-color mark and bounded-slice sweep for long-lived heaps (#5715). (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_GC_ALLOC_ONLY` | Flag | Production | Benchmark-only LBO baseline: allocate but never collect (#5743). Unbounded memory growth; never arm in production. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_GC_PACE` | Text | Production | Adaptive GC pacer: off \\| cpu=<pct>[,pause=<us>] (default cpu=5,pause=1500; #5739). (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_GC_PAGE_RETURN` | Text | Production | Enable THP-safe MADV_NOHUGEPAGE+MADV_DONTNEED OS page return for empty regions and SoA tails (#5738). (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_GC_REGION_KB` | Text | Production | Region size in KiB for the regionized heap (64..1024, power of 2, default 256; #5738). (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_GC_HEAP_RESERVE_MB` | Text | Production | Warm free-region reserve watermark in MiB retained before scavenging pages to OS (#5738). (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_GC_RECLAIM_OFF` | Flag | Production | Disable arena reclamation. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_GC_SATB_MAX` | Size | Production | SATB queue entry cap before degrading concurrent/incremental mark to short STW remark (#5740). (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_GC_SLICE_US` | Duration | Production | Target per-slice STW budget in microseconds for incremental GC (#5715). 8 ms lets a remark/mark slice finish under offload-heavy load (#5923). (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_GC_SLO_PACE` | Text | Production | Enable SLO-driven adaptive GC pacing with hysteresis over allocation rate, survival ratio, STW P95, and memory pressure (0/off falls back to #6080 static thresholds; #6091). (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_GC_STICKY` | Flag | Production | Enable the non-moving sticky-mark-bit generational minor GC (#5744, default on since #6088; set to 0/off/false to disable as fallback). (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_GC_TLAB` | Text | Production | Enable per-thread 256-slot PairTlab lock-free bump allocation over chunked PairHeap (#5740). (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_GC_TRACE` | Text | Diagnostic | Emit JSONL runtime GC/grow pause trace events to stderr (=1) or a file path (#5713). (诊断/观测开关;可安全保留,默认关闭且不得改变默认路径语义) |
| `AURA_GC_VERIFY` | Flag | Diagnostic | Verify GC write paths while marking: report shared -> private (arena-owned) edges that escaped promotion (#5736). (诊断/观测开关;可安全保留,默认关闭且不得改变默认路径语义) |
| `AURA_GC_WATCHDOG_MS` | Size | Diagnostic | GC/safepoint progress watchdog threshold in milliseconds (default 2000; #6139). (诊断/观测开关;可安全保留,默认关闭且不得改变默认路径语义) |
| `AURA_GC_WATCHDOG_FAIL` | Flag | TestOnly | Test-only: fail-close the process when the GC progress watchdog fires (#6139). (仅测试/诊断注入开关;生产构建不得依赖其语义,设置时给出告警) |
| `AURA_ERROR_STORE_SLOTS` | Size | Production | Capacity of the primitive error-cause store in slots (default 32768). Exhaustion returns an explicit resource-exhausted error and bumps gc-error-exhausted (#6133). (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_FLOAT_POOL_MAX_SLOTS` | Size | Production | Maximum JIT boxed-float pool slots (default 2^28). Exhaustion returns an explicit error value and bumps gc-float-pool-exhausted (#6133). (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_JIT_STRING_POOL_MAX_SLOTS` | Size | Production | Maximum JIT string pool slots (default 2^28). Exhaustion returns an explicit error value and bumps gc-jit-string-pool-exhausted (#6133). (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_GC_LIVENESS_VERIFY` | Flag | Diagnostic | Independent of AURA_GC_VERIFY: at each completed GC cycle, run a full reference mark from roots and fail on missed/residual marks across every managed heap (#6129). (诊断/观测开关;可安全保留,默认关闭且不得改变默认路径语义) |
| `AURA_GC_VERIFY_INJECT_MISS` | Flag | TestOnly | Test-only: deliberately skip one escape promotion so AURA_GC_VERIFY has a positive case. Never arm in production (#5736). (仅测试/诊断注入开关;生产构建不得依赖其语义,设置时给出告警) |
| `AURA_GC_BARRIER_FORCE_SATB` | Flag | TestOnly | Measurement-only: set the SATB bit without a marking cycle so the write benchmark times the flag-set dispatch. Never a correctness mode (#5736). (仅测试/诊断注入开关;生产构建不得依赖其语义,设置时给出告警) |
| `AURA_GENERAL_OBJECT_PIN` | Flag | Production | Require general objects to be pinned. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_GRADUAL_PERMISSIVENESS` | Text | Production | Gradual typing permissiveness level. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_GRANT_EPOCH_RETAIN` | Flag | Production | Retain capability grants across epoch changes. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_HARD_CAPTURE_TENANT` | Text | Production | Tenant id whose captures are hard-isolated. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_HARD_FIBER_ISOLATION` | Flag | Production | Enable hard fiber isolation. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_HARD_RESIDUAL_DEFER` | Flag | Production | Legacy alias: hard residual defer policy. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_HARD_TYPE_GATE_ABORT` | Flag | Production | Abort on hard post-mutate type gate findings. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_HEAP_MAX` | Text | Production | Process memory limit override for the heap budget, e.g. 2G / 512M. Default: 60% of the cgroup (v2 memory.max / v1 limit_in_bytes) or physical memory (#5742). (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_HEAP_NATIVE_RESERVED` | Text | Production | Native (non-Aura) memory reserved out of the #5742 heap budget, e.g. 512M. Subtracted from RSS before pressure/OOM; extensions may also register bytes at runtime via heap_budget::note_native_reserved (#5927). (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_HOLD_BUDGET_INBODY_BOUND_US` | Duration | Production | In-body hold budget for bounded loops, in microseconds. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_HOTNESS` | Flag | Production | Enable unified adaptive-compilation hotness counters (default on; 0 disables; #6025). (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_HOTNESS_CAP` | Size | Production | Maximum unified hotness counter table entries before LRU eviction (#6025). (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_HOTNESS_GC_TICKS` | Size | Production | GC cycles per lazy hotness decay tick; 0 disables automatic decay ticks (#6025). (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_HOT_HARDEN` | Flag | Production | Enable hot-path hardening contracts. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_HTTP_PORT` | Integer | Production | Port for the HTTP serve endpoint. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_HTTP_TIMEOUT` | Duration | Production | HTTP request timeout in seconds. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_IR_DIRTY_BATCH_ONLY` | Flag | Production | Recompute dirty IR only for batched units. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_IR_MAX_CALL_DEPTH` | Integer | Production | Maximum IR call depth. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_IR_PIPELINE_TRACE` | Flag | Diagnostic | Trace IR pipeline passes. (诊断/观测开关;可安全保留,默认关闭且不得改变默认路径语义) |
| `AURA_JIT_DEFUSE_WORD` | Text | Production | Defuse word checked by the JIT prologue guard. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_JIT_DEOPT_STORM_N` | Integer | Production | Deopt count that classifies as a deopt storm. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_JIT_FORCE_GENERIC` | Flag | TestOnly | Force the JIT to skip speculative shape/type specialization. (仅测试/诊断注入开关;生产构建不得依赖其语义,设置时给出告警) |
| `AURA_JIT_FORCE_GUARD_DEOPT` | Flag | TestOnly | Force the JIT guard to deopt. (仅测试/诊断注入开关;生产构建不得依赖其语义,设置时给出告警) |
| `AURA_JIT_FORCE_SPECIALIZE` | Flag | TestOnly | Force the JIT to install the static slot-type specialization map. (仅测试/诊断注入开关;生产构建不得依赖其语义,设置时给出告警) |
| `AURA_JIT_SPEC_TRACE` | Flag | Diagnostic | Trace JIT specialization decisions. (诊断/观测开关;可安全保留,默认关闭且不得改变默认路径语义) |
| `AURA_JIT_ADAPTIVE` | Flag | Production | Enable adaptive compilation (default on; 0 falls back to legacy behavior; #6035). (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_JIT_ADAPTIVE_TRACE` | Flag | Diagnostic | Structured adaptive JIT trace events to stderr (default off; #6035). (诊断/观测开关;可安全保留,默认关闭且不得改变默认路径语义) |
| `AURA_JIT_CODE_CACHE_MB` | Size | Production | Debug override for the adaptive native code cache byte budget in MB (#6034). (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_JIT_FRAME_DEOPT` | Flag | Production | Enable frame-level JIT deopt. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_JIT_GLOBAL_EPOCH_INVALIDATE` | Flag | Production | Invalidate JIT code on global epoch change. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_JIT_L1` | Flag | Production | Enable the L1 JIT tier. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_JIT_L2` | Flag | Production | Enable the L2 JIT tier. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_JIT_OSR` | Flag | Production | Enable on-stack replacement. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_JIT_OSR_N` | Integer | Production | Loop trip count that triggers OSR. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_JIT_PROLOGUE_WORD` | Text | Diagnostic | Prologue word expected by the JIT guard. (诊断/观测开关;可安全保留,默认关闭且不得改变默认路径语义) |
| `AURA_JIT_REUSE_LOWERING` | Flag | Production | Reuse lowered IR across JIT compilations. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_JIT_SR` | Flag | Production | Enable the JIT superword/vector path. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_PERF_MAP` | Flag | Production | Write /tmp/perf-<pid>.map entries for JIT-compiled Lisp functions (Issue #5409). (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_JOIN_FAIL_ACTION` | Text | TestOnly | Action on join failure: abort\\|warn. (仅测试/诊断注入开关;生产构建不得依赖其语义,设置时给出告警) |
| `AURA_KEEP_GOING` | Flag | Production | Continue past errors (keep-going mode). (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_LAYERED_COERCION_DIVERGE_HARD` | Flag | Production | Hard-fail when layered coercion paths diverge. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_LINEAR_AUDIT_ALWAYS` | Flag | Production | Always run the linear capability audit. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_LINEAR_CROSS_CLOSURE_DEPTH` | Integer | Production | Depth limit for linear cross-closure analysis. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_LINEAR_CROSS_CLOSURE_HARD` | Flag | Production | Hard-fail linear cross-closure violations. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_LINEAR_ENFORCE` | Text | Production | Linear capability enforcement mode. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_LOCK_ORDER_AUDIT` | Flag | Production | Enable lock-order auditing. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_LOCK_ORDER_CANARY` | Flag | Production | Arm the lock-order canary. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_LSP_DEBOUNCE_MS` | Duration | Production | LSP didChange debounce before publishDiagnostics, in milliseconds (default 300). (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_MACRO_HYGIENE_DEPTH_CAP` | Integer | Production | Macro expansion depth cap for hygiene checks. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_MACRO_HYGIENE_PASS_CAP` | Integer | Production | Macro pass count cap for hygiene checks. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_MAILBOX_DEFER_STARVATION_MS` | Duration | Production | Mailbox defer starvation threshold in milliseconds. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_MAILBOX_HOLD_DRAIN_BUDGET_US` | Duration | Production | Mailbox hold drain budget in microseconds. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_MAILBOX_UNDER_BOUNDARY_WAIT_SLO_US` | Duration | Production | Mailbox wait SLO under mutation boundary, in microseconds. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_MID_FALLBACK_SLO_BP` | Integer | Production | Mutation-boundary fallback SLO in basis points. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_MOD_TIMING` | Flag | Diagnostic | Print per-module exclusive/inclusive require phase timings and process boot timeline to stderr. (诊断/观测开关;可安全保留,默认关闭且不得改变默认路径语义) |
| `AURA_MOD_TIMING_JSON` | Flag | Diagnostic | Emit machine-readable JSON lines for module phase timings and process boot timeline to stderr. (诊断/观测开关;可安全保留,默认关闭且不得改变默认路径语义) |
| `AURA_MOVING_PIN_CONTRACT` | Flag | Production | Enable the moving-pin contract. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_MOVING_UNTRACKED` | Flag | Production | Allow moving objects that are not tracked. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_MT_AUTODETECT` | Flag | Production | Autodetect multi-tenant mode. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_MULTI_TENANT` | Flag | Production | Enable multi-tenant isolation. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_MUTATE_INVALIDATE_COARSE` | Flag | Production | Use coarse invalidation after mutation. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_MUTATE_MAILBOX_REJECT_THRESHOLD` | Integer | Production | Mailbox reject count that triggers escalation. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_MUTATE_MAILBOX_STRICT` | Flag | Production | Strict mailbox discipline for mutation. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_MUTATE_TYPE_GATE` | Text | Production | Post-mutate type gate mode. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_MUTATION_AUDIT_WAL` | Path | Production | Mutation audit WAL path. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_MUTATION_CONCURRENCY_HEALTH_BUDGET_BP` | Integer | Production | Mutation concurrency health budget in basis points. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_MUTATION_HOLD_BUDGET_HARD` | Flag | Production | Make mutation hold budget overruns hard. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_MUTATION_HOLD_BUDGET_US` | Duration | Production | Mutation hold budget in microseconds. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_MUTATION_HOLD_SLO_SOFT` | Flag | Production | Soft mutation hold SLO (warn only). (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_MUTATION_HOLD_SLO_US` | Duration | Production | Mutation hold SLO in microseconds. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_MUTATION_HOLD_STRICT` | Flag | Production | Strict mutation hold accounting. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_NAMED_NAME_FALLBACK_HARD` | Flag | Production | Hard-fail named JIT name fallback. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_NESTED_CASCADE_RELOWER` | Flag | Production | Enable nested cascade relowering. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_OBS` | Flag | Diagnostic | Enable observability counters. (诊断/观测开关;可安全保留,默认关闭且不得改变默认路径语义) |
| `AURA_OBS_LOG` | Path | Diagnostic | Observability log path. (诊断/观测开关;可安全保留,默认关闭且不得改变默认路径语义) |
| `AURA_OCCURRENCE_GOAL_QUERY_CAP` | Integer | Production | Cap on occurrence goal queries per evaluation. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_OCCURRENCE_PERSIST` | Flag | Production | Persist occurrence goals. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_OCCURRENCE_PERSIST_CAP` | Size | Production | Cap on persisted occurrence goals. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_ORCH_BP_ADMIT_THRESHOLD` | Integer | Production | Backpressure admit threshold for the orchestrator. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_ORCH_BP_DECAY_MS` | Duration | Production | Backpressure decay window in milliseconds. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_ORCH_BP_WINDOW_MS` | Duration | Production | Backpressure measurement window in milliseconds. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_ORCH_PRODUCER_BP_BUDGET` | Integer | Production | Producer backpressure budget. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_ORPHAN_REAP_INTERVAL_MS` | Duration | Production | Orphan fiber reap interval in milliseconds. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_PANIC_CONTRACT` | Flag | Production | Enable panic contracts. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_PARALLEL_INTEND_FORCE_LOCK` | Flag | TestOnly | Force the parallel-intent lock. (仅测试/诊断注入开关;生产构建不得依赖其语义,设置时给出告警) |
| `AURA_PARALLEL_REQUIRE_REGION_KEYS` | Flag | Production | Require region keys for parallel regions. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_PARTIAL_CONE_COMMIT_HARD` | Flag | Production | Hard-fail partial-cone commits. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_PARTIAL_CONE_HARD` | Flag | Production | Hard-fail partial-cone violations. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_PARTIAL_CONE_SOFT` | Flag | Production | Allow Soft partial-cone handling. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_PATH` | Path | Production | Extra search path for project entry resolution. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_PCV_TLS` | Flag | Production | Use the persistent-child-vector TLS fast path. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_PERSIST_DIR` | Path | Production | Directory for persisted runtime state. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_PHASE_STATS` | Flag | Diagnostic | Collect per-phase timing statistics. (诊断/观测开关;可安全保留,默认关闭且不得改变默认路径语义) |
| `AURA_PIPELINE_STRICT` | Flag | Production | Strict pipeline mode: no silent tree-walker fallback. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_PRESET` | Text | Production | Preset name (dev\\|ci\\|prod) selecting defaults. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_PRIMITIVES` | Text | Production | Restrict the primitive set to the named list. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_PRODUCTION_DEFAULTS` | Flag | Production | Apply production security defaults. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_QUERY_EPOCH_STRICT` | Flag | Production | Strict epoch checks for queries. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_RECLAIMED_QUOTA_TIMEOUT_MS` | Duration | Production | Reclaimed quota timeout in milliseconds. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_REEMIT_FORCE_DRAIN_DEADLINE_MS` | Duration | TestOnly | Deadline for forced reemit drain. (仅测试/诊断注入开关;生产构建不得依赖其语义,设置时给出告警) |
| `AURA_REEMIT_KEEP_FAIL` | Flag | TestOnly | Keep failed reemit artifacts. (仅测试/诊断注入开关;生产构建不得依赖其语义,设置时给出告警) |
| `AURA_REEMIT_KEEP_FAIL_N` | Integer | TestOnly | Number of failed reemit artifacts to keep. (仅测试/诊断注入开关;生产构建不得依赖其语义,设置时给出告警) |
| `AURA_REEMIT_SOFT_ENTER` | Flag | Production | Allow Soft entry into reemit. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_REEMIT_SUCCESS_SYNC_COVERED_CAP` | Size | Production | Cap on success-sync covered reemit entries. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_REGEX_MAX_INPUT` | Size | Production | Maximum regex input length. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_REGEX_TIMEOUT_MS` | Duration | Production | Regex match timeout in milliseconds. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_REPL_RECORD` | Path | Production | Record REPL sessions to this path. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_REQUEST_ARENA` | Flag | Production | Enable automatic request-level arena wrapping in serve/fiber entries (#5714). (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_REQUIRE_STABLE_ID_FOR_AOT` | Flag | Production | Require a stable id before AOT emit. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_RESIDUAL_DEFER_POLICY` | Text | Production | Residual defer policy: soft\\|clear\\|hard. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_RESIDUAL_REMOUNT_BUDGET` | Size | Production | Residual remount budget. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_RESIDUAL_SID0_CAP` | Size | Production | Cap on residual stable-id 0 entries. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_RESTAMP_BUDGET_NODES` | Size | Production | Restamp node budget. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_RESTAMP_HOT_CONE_FRAC` | Real | Production | Hot-cone fraction for restamping. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_RESTAMP_POLICY` | Text | Production | Restamp policy selector. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_RESTORE_DEP_GRAPH_FULL` | Flag | Production | Restore the full dependency graph on snapshot restore. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_RESTORE_EPOCH_SOURCE_DIFF` | Flag | Production | Restore epoch source differences. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_ROOT_REMAP_CONTRACT` | Flag | Production | Enable the root remap contract. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_RUNTIME_DIR` | Path | Production | Runtime state directory. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_SANDBOX` | Text | Production | Sandbox mode: off\\|restricted\\|strict (default: build/profile driven). (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_SANDBOX_ASSERT` | Flag | Production | Assert sandbox mode triple equality after every set_mode. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_SECURITY_HEALTH_BUDGET_BP` | Integer | Production | Security health failure budget in basis points. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_SELF` | Path | Production | Path of the running binary/self reference. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_SHAPE_HIGH_MUTATION` | Flag | Production | Shape profiler: track high-mutation shapes. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_SHAPE_STORM_ADAPTIVE_BOOST` | Flag | Production | Shape profiler: adaptive boost during shape storms. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_SHAPE_STORM_ISOLATION` | Flag | Production | Shape profiler: isolate shape storms. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_SHAPE_TLS_MERGE` | Flag | Production | Shape profiler: merge per-thread shape stats. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_STABLE_REF_EXPORT_HARD_REJECT` | Flag | Production | Hard-reject exports of unstable refs. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_STEAL_SNAPSHOT_HARD` | Flag | Production | Hard steal-snapshot enforcement. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_STEAL_SNAPSHOT_HARD_ABORT` | Flag | Production | Abort on hard steal-snapshot violations. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_STEAL_SNAPSHOT_SOFT` | Flag | Production | Soft steal-snapshot mode (ignored when production-locked). (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_STORM_ISOLATION` | Flag | Production | Enable generic storm isolation. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_SYNC_REMOUNT_ANON` | Flag | Production | Sync remount of anonymous captures. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_SYNC_REMOUNT_PURE_ANON_BUDGET` | Size | Production | Budget for pure-anonymous sync remounts. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_TEST_FIBER_MPROTECT_FAIL` | Flag | TestOnly | Test hook: force mprotect failure in fiber stacks. (仅测试/诊断注入开关;生产构建不得依赖其语义,设置时给出告警) |
| `AURA_TIER_JIT` | Flag | Production | Enable the JIT tier. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_JIT` | Flag | Production | Enable JIT/tier execution (0 disables). (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_TIER_JIT_HOT` | Flag | Production | Enable hot-function JIT promotion. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_TIER_JIT_SYNC` | Flag | Production | Synchronous JIT compilation. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_TIER_JIT_TRACE` | Flag | Diagnostic | Trace JIT tier transitions. (诊断/观测开关;可安全保留,默认关闭且不得改变默认路径语义) |
| `AURA_TL_ARENA_INITIAL_MB` | Size | Production | Initial thread-local arena size in MiB. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_TRUNCATE_COMMIT_HARD` | Flag | Production | Hard-fail truncate commit violations. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_TRUTHY_WARN` | Flag | Production | Warn when a value is coerced to truthy. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_TW_PLAIN_PARK_OFF` | Flag | Production | Tree-walker: disable plain park. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_TYPECHECK_METRICS` | Flag | Diagnostic | Collect type-checker metrics. (诊断/观测开关;可安全保留,默认关闭且不得改变默认路径语义) |
| `AURA_TYPED_AUDIT` | Flag | Production | Enable typed mutation audit. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_TYPE_DEP_FANOUT_CAP` | Size | Production | Cap on type dependency fanout. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_TYPE_SYSTEM_HEALTH_BUDGET_BP` | Integer | Production | Type-system health budget in basis points. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_VERBOSE` | Flag | Production | Verbose diagnostics. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_VERBOSE_ENVFRAME` | Flag | Production | Verbose environment frame dumps. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_WAL_APPEND_FAIL_SLO` | Flag | TestOnly | Enable the WAL append failure SLO. (仅测试/诊断注入开关;生产构建不得依赖其语义,设置时给出告警) |
| `AURA_WAL_APPEND_FAIL_SLO_BP` | Integer | TestOnly | WAL append failure SLO in basis points. (仅测试/诊断注入开关;生产构建不得依赖其语义,设置时给出告警) |
| `AURA_WORKSPACE_CONCURRENT_MUTATION_POLICY` | Text | Production | Workspace concurrent mutation policy. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_WORKSPACE_SPECIALIZE_CAP` | Size | Production | Whole-workspace IR specialize cap in lambda defines (#5388); 0 disables the full-workspace pass. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_YIELD_HELD_ABORT` | Flag | Production | Abort when yielding while holding a lock. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_FEEDBACK_BACK_EDGES` | Size | Production | Type-feedback back-edge budget; unset uses the compiled default. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_FEEDBACK_PROFILE` | Flag | Diagnostic | Enable P2 per-argument value and call-target profile recording (default on; 0 disables; #6026). (诊断/观测开关;可安全保留,默认关闭且不得改变默认路径语义) |
| `AURA_FEEDBACK_ENTRIES` | Size | Production | Type-feedback entry budget; unset uses the compiled default. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_FEEDBACK_TLS_CACHE` | Flag | Production | Multi-function TLS enter cache for type feedback; 0 restores the single-slot cache. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_OFFLOAD_QUEUE_CAP` | Size | Production | Offload pool queue capacity. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_OFFLOAD_THREADS` | Size | Production | Offload pool thread count. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_QUOTA_PER_TENANT` | Flag | Production | Arm per-tenant resource quota tracking. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_STDLIB_DIR` | Path | Production | Directory holding the Aura standard library sources. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_TENANT_FS_ROOT` | Path | Production | Filesystem root exposed to the current tenant. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_WAL_APPEND_FAIL_CLOSED` | Flag | TestOnly | Arm WAL append failure fail-closed handling. (仅测试/诊断注入开关;生产构建不得依赖其语义,设置时给出告警) |
| `AURA_WAL_APPEND_FAIL_OPEN` | Flag | TestOnly | Arm WAL append failure fail-open handling. (仅测试/诊断注入开关;生产构建不得依赖其语义,设置时给出告警) |
| `AURA_WAL_MAX_SEGMENTS` | Size | Production | WAL segment retention cap; 0 keeps every segment. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_WAL_MID_LOOKUP_SEGMENTS` | Size | Production | Segment window for mid-WAL lookups. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_REStamp_SLO_US` | Duration | Production | Restamp SLO budget in microseconds (legacy mixed-case name). (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_FIBER_PRIVATE_HEAP` | Flag | Production | Run each fiber:spawn body in a fiber-private heap frame: whole-block reclaim at body exit, graduation to the shared heap past a per-fiber budget (#5761). Default off (#6082): long-lived connection fibers pin ungraduated slots (~8x live inflation, -88% server RPS); use per-request RequestArena (#6079) for HTTP requests. (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
| `AURA_FIBER_PRIVATE_WINDOW` | Size | Production | Objects a fiber-private heap frame holds before they graduate to the shared heap (min 256; #5761). (生产可调开关(资源/调度/安全/兼容性);按部署配置使用) |
