# Thread-Local 状态审计(#6137)

本清单由 `python3 scripts/tools/audit_thread_local.py` 从 `src/` 自动生成,
逐项标注用途分类与所有者/生命周期结论。缓存类 TLS 的 owner 校验规则
(`Evaluator instance_id` / `FlatAST name_res_uid` / `epoch`)与回归测试见
`tests/compiler/test_tls_context_isolation.cpp`。

- 总数: **474** 处 `thread_local`
- 分类: GC collector state=1, GC poll scalar=1, GC root segment=2, GC root segment pointer=1, GC safepoint state=5, GC/context state=12, cache/memo=21, execution-context pool=1, owner-keyed cache=9, owner-keyed meter=2, scalar/transient=77, scope-keyed stack=1, scope-keyed state=1, scoped execution cache=1, thread-local state=338, transient park=1

## 重点绑定(本次审计确认)

| 状态 | 分类 | 结论 |
| --- | --- | --- |
| `tls_apply_meter_5520` | owner-keyed meter | Evaluator* + instance_id 校验; 跨 Evaluator 重置 (bind_apply_meter_5520) |
| `tls_tw_meter_5066` | owner-keyed meter | Evaluator* + owner_instance 校验; flush 校验 expected owner |
| `tls_fast_i_5066` | owner-keyed cache | flat pointer + flat_uid + flat_gen 三重校验 (FastISite) |
| `tls_fast_flat_5066` | scoped execution cache | FastFlatScope5066 RAII 保存/恢复 per-eval flat 指针 |
| `tls_tw_meta_5066` | owner-keyed cache | instance_id + cid + epoch 校验; 顶层 eval 清空 |
| `tls_set_cell_5066` | owner-keyed cache | flat_uid + env + top_gen + cells_n 校验 |
| `tls_top_cell_var_5066` | owner-keyed cache | flat_uid + sym 索引 + top_gen/flat_gen 校验 |
| `tls_call_closure_5838` | owner-keyed cache | flat_uid + call_id + top_gen/flat_gen 校验; 顶层 eval 清空 |
| `tls_prim_call_5066` | owner-keyed cache | flat_uid + node + top_gen/flat_gen 校验 |
| `tls_var_res_5066` | owner-keyed cache | name_res_uid + node + sym 索引, 记录 flat_gen/uid |
| `tls_hyg_memo_5532` | owner-keyed cache | flat_uid + flat pointer + site/epoch/body_id/expand 校验 |
| `tls_closure_tags_5933` | owner-keyed cache | instance (Evaluator id) 不匹配即清空 |
| `tls_call_env_pool_5838` | execution-context pool | 每个 lease 经 reset_for_delegated_call 重设 owner_/pool/arena_frame_id; 释放时 release_call_frame_refs |
| `tls_linear_borrows_5935` | scope-keyed state | 记录 flat/generation/cell/env; scope 结束与顶层 eval 清空 |
| `t_legacy_macro_frames_4775` | scope-keyed stack | LegacyMacroFrameGuard4775 RAII push/pop; 仅当前动态作用域 |
| `pending_apply_diagnostic` | transient park | 每次原语调用前清空, consume 即 reset; 不跨 eval 持有 |
| `t_tw_cur` | GC root segment pointer | TwRootSet* 当前 fiber/线程段; 段本体注册在 g_tw_registry 并由 STW 快照读取 |
| `t_tw_default` | GC root segment | TwRootSet 默认线程段; 注册进 g_tw_registry |
| `t_tw_prev` | GC root segment | fiber 段栈; 迁出/回收时消费 |
| `t_tw_plain_parked` | GC safepoint state | plain 段 park 握手标志; 随线程 safepoint 生命周期 |
| `t_tw_plain_body_parked` | GC safepoint state | plain body park 握手标志 |
| `t_tw_plain_park_depth` | GC safepoint state | park 嵌套深度 |
| `t_tw_park_fiber_set` | GC safepoint state | park 期间当前 fiber 段指针 |
| `t_tw_park_outer_code` | GC safepoint state | park 外层返回码 |
| `t_tw_stw_owner` | GC collector state | 仅 STW 收集线程置位; 离开 epoch 复位 |
| `t_tw_pending_poll` | GC poll scalar | safepoint 轮询计数; 与 Evaluator 状态无关 |

## 全量清单

| 文件:行 | 声明 | 分类 | 所有者/生命周期结论 |
| --- | --- | --- | --- |
| `src/bus/transport.cpp:73` | `thread_local int g_capture_fd = -1;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/bus/transport.cpp:74` | `thread_local std::vector<std::byte>* g_capture_bytes = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/agent_name_table.h:7` | `// service.ixx's direct include of serve/fiber.h (g_current_fiber thread_local` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/agent_name_table_fwd.h:9` | `// with service.ixx's direct include of serve/fiber.h via thread_local` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aot_host_abi.cpp:49` | `thread_local void* t_owner = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aot_host_abi.cpp:50` | `thread_local void* t_eval = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aot_host_abi.cpp:51` | `thread_local int t_eval_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/aot_host_abi.cpp:52` | `thread_local int t_collecting = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aot_host_abi.cpp:53` | `thread_local std::vector<HostFrame*> t_stack;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit.cpp:4440` | `// Issue #900: bound catchall cache (was unbounded thread_local map).` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/compiler/aura_jit.cpp:4442` | `static thread_local std::unordered_map<llvm::Function*, llvm::BasicBlock*>` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_bridge.cpp:1506` | `thread_local void* g_aot_register_owner_eval = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_bridge.cpp:1511` | `thread_local void* g_aot_reemit_owner_eval = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_bridge.cpp:2473` | `static thread_local int g_cross_eval_epoch_force_bump = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/aura_jit_bridge.cpp:2477` | `static thread_local int g_cross_eval_hard_owner_scoped_pref = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_bridge.cpp:3633` | `static thread_local int g_jit_prologue_deopt_sentinel = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_bridge.cpp:3677` | `static thread_local int g_jit_frame_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/aura_jit_bridge.cpp:3678` | `static thread_local int g_jit_depth_exceeded = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/aura_jit_bridge.cpp:3679` | `static thread_local int g_jit_depth_limit_hit = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/aura_jit_bridge.cpp:3680` | `static thread_local char g_jit_depth_message_buf[64];` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/aura_jit_bridge.cpp:4599` | `thread_local int t_auto_retry_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/aura_jit_runtime.cpp:777` | `static thread_local std::uint64_t g_tls_pair_l2_defuse_stamp = UINT64_MAX;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_runtime.cpp:5385` | `thread_local CacheHitRepublishTls g_cache_hit_republish;` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/compiler/aura_jit_runtime.cpp:6041` | `thread_local IrGateTls4709 tls;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_runtime.cpp:6049` | `thread_local bool allow = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_runtime.cpp:6359` | `thread_local int64_t g_native_self_id = -1;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_runtime.cpp:7159` | `static thread_local int64_t g_tier_self_cell_idx_4682 = -1;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_runtime.cpp:7160` | `static thread_local int64_t g_tier_self_cell_word_4682 = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_runtime.cpp:7175` | `static thread_local bool g_runtime_reset_suppressed = false;` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/compiler/aura_jit_runtime.cpp:7310` | `static thread_local std::string tls;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_runtime.cpp:7328` | `static thread_local std::string tls;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_runtime.cpp:7619` | `thread_local PairSlot* t_pair_slot_free[kPairSlotFreeMax];` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/aura_jit_runtime.cpp:7620` | `thread_local std::uint32_t t_pair_slot_free_n = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/aura_jit_runtime.cpp:7691` | `static thread_local std::uint64_t allocs_5518 = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_runtime.cpp:7985` | `static thread_local std::uint32_t prim_call_sample_n = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_runtime.cpp:8685` | `// thread_local storage). Each fiber gets its own` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_runtime.cpp:8692` | `// pre-#195 thread_local version.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_runtime.cpp:8801` | `// thread_local g_ex_stack).` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_runtime.cpp:8905` | `static thread_local int display_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/aura_jit_runtime.cpp:9486` | `static thread_local std::string tls;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_runtime.cpp:9586` | `static thread_local StringSlotTlab tlab;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_runtime.cpp:9667` | `static thread_local std::string tls_ref;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_runtime.cpp:9686` | `static thread_local std::string tls_content;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_runtime.cpp:9987` | `// the old thread_local g_ex_stack.clear() with a call` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/castop_density_policy.hh:59` | `inline thread_local std::uint32_t t_density_decision_closed{0};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/cct_probe.hh:50` | `static thread_local const bool on = [] {` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/cct_probe.hh:58` | `static thread_local Recorder r;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/codec_inflight_roots.hh:171` | `thread_local PendingSlot slot;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/coercion_map.ixx:357` | `inline thread_local std::uint64_t s_coercion_active_mutation_id = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/coercion_map.ixx:358` | `inline thread_local std::uint32_t s_coercion_active_predicate = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/coercion_map.ixx:1400` | `inline thread_local std::vector<aura::compiler::dirty::NodeId> g_coerced_nodes_in_boundary_tls;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/coercion_map.ixx:1401` | `inline thread_local std::uint64_t g_coerced_nodes_in_boundary_depth_tls = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/coercion_map.ixx:1402` | `inline thread_local CoercionMapApplyJournal g_tls_coercion_map_apply_journal{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/coercion_provenance_policy.hh:115` | `inline thread_local bool s_blame_soft_escalate_this_boundary = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/coercion_provenance_policy.hh:148` | `inline thread_local bool s_provenance_miss_this_boundary = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/dirty_propagation.ixx:610` | `inline thread_local std::vector<NodeId> t_last_type_cone_ast{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/dirty_propagation.ixx:613` | `inline thread_local std::vector<NodeId> t_mirror_owned_deps{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/dirty_propagation.ixx:631` | `inline thread_local std::vector<NodeId> t_residual_castop_ast{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/dirty_propagation.ixx:632` | `inline thread_local std::vector<NodeId> t_residual_castop_blocks{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/dirty_propagation.ixx:636` | `inline thread_local bool t_residual_castop_undermark_pending = false;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/dirty_propagation.ixx:649` | `inline thread_local std::uint64_t t_residual_castop_content_epoch{0};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/dirty_propagation.ixx:650` | `inline thread_local std::uint64_t t_residual_castop_write_epoch{0};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:675` | `static thread_local std::uint32_t sample_count = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator.ixx:3592` | `// thread_local depth below: Env::lookup / Env::lookup_cell_index load it` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:3594` | `// never opens an overlay pays exactly one thread_local read per env` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:3596` | `extern thread_local std::uint32_t t_fiber_cow_overlay_depth;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator.ixx:4272` | `static thread_local std::array<SymTlsEntry6075, kSymTlsSize> tls_sym{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:9283` | `// Once per eval_flat_body entry. thread_local sample counters stay here.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:10800` | `inline static thread_local const Evaluator* tls_cli_spawn_gate_owner_ = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:11482` | `// a fresh append. NOT thread_local — the (mutate:*) primitives go` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:11908` | `// bump. thread_local keeps the arming on the thread that armed it.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:11909` | `inline static thread_local bool fine_rollback_for_next_boundary_ = false;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator.ixx:11913` | `inline static thread_local bool heap_slot_quiet_for_next_boundary_ = false;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator.ixx:12889` | `// Issue #991: hot path uses thread_local copies (eval_flat);` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:13209` | `// thread_local state). Clearing it in ~Evaluator makes a stale release` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:13421` | `static thread_local int depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator.ixx:13557` | `inline static thread_local bool force_lightweight_checkpoint_for_next_boundary_ = false;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator.ixx:13561` | `inline static thread_local bool skip_heavy_checkpoint_for_next_boundary_ = false;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator.ixx:15451` | `static thread_local std::uint32_t sample_counter = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator.ixx:16260` | `static thread_local TlsArena tls;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:16370` | `static thread_local TlsSlab tls;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:22522` | `// The boundary is per-fiber (thread_local stack) so concurrent` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:22672` | `// The `static thread_local std::vector<...> g_mutation_stack`` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:22681` | `static thread_local std::vector<MutationCheckpoint> g_main_thread_stack;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:22682` | `static thread_local std::vector<YieldBoundaryCheckpoint> g_main_thread_yield_checkpoints;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:22689` | `static thread_local void* g_current_fiber_void;` | GC/context state | 线程/fiber 执行上下文状态; 由 safepoint/segment 生命周期管理 |
| `src/compiler/evaluator.ixx:22693` | `static thread_local std::uint64_t tls_fiber_mint_override_;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:22900` | `// Issue #236 follow-up / #1746: per-fiber (thread_local) depth` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:22903` | `// `thread_local std::unordered_map<std::uint64_t, std::unordered_map<std::uint64_t, int>>`` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:24183` | `thread_local std::uint32_t depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator.ixx:24187` | `static thread_local bool read_held = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:24191` | `static thread_local bool write_held = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:24195` | `static thread_local std::uint32_t shared_adopt_count = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator.ixx:24199` | `static thread_local std::uint32_t unique_adopt_count = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_ctor.cpp:43` | `static thread_local std::vector<aura::messaging::HeapMutexFn> g_heap_mutex_stack;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_ctor.cpp:549` | `// Fiber TenantScope lifecycle: a resume scope left in thread_local` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_env.cpp:320` | `// (thread_local since lookup can be called from multiple fibers).` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_env.cpp:335` | `// eval_flat C-stack depth). Pure thread_local summed concurrent stackful` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_env.cpp:415` | `static thread_local std::array<TopEnvLookupCacheEntry, kTopEnvLookupCacheSize> cache{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_env.cpp:426` | `thread_local int t_env_bind_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_env.cpp:494` | `// the same check runs after them (below). Fast path: one thread_local` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_env.cpp:2669` | `static thread_local const std::uint64_t token = []() noexcept {` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_env.cpp:2694` | `static thread_local EnvFrameTlab tlab;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_env.cpp:2990` | `static thread_local EnvFrameTlab tlab;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_env.cpp:3234` | `thread_local CallEnvMemo5521 tls_call_env_memo_5521;` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/compiler/evaluator_env.cpp:5283` | `static thread_local int compact_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_env.cpp:6741` | `// private. Fast path: one thread_local load.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:105` | `static thread_local std::uint64_t last_us = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_eval_flat.cpp:620` | `thread_local ApplyDensifySeqTls t{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:741` | `thread_local bool t_apply_densify_refused = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:1039` | `thread_local ApplyClosureTlsCache cache{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:1071` | `thread_local ApplyMeter5520 tls_apply_meter_5520;` | owner-keyed meter | Evaluator* + instance_id 校验; 跨 Evaluator 重置 (bind_apply_meter_5520) |
| `src/compiler/evaluator_eval_flat.cpp:1395` | `thread_local TwRootSet* t_tw_cur = nullptr;` | GC root segment pointer | TwRootSet* 当前 fiber/线程段; 段本体注册在 g_tw_registry 并由 STW 快照读取 |
| `src/compiler/evaluator_eval_flat.cpp:1396` | `thread_local TwThreadDefaultSeg t_tw_default;` | GC root segment | TwRootSet 默认线程段; 注册进 g_tw_registry |
| `src/compiler/evaluator_eval_flat.cpp:1397` | `thread_local std::vector<TwRootSet*> t_tw_prev;` | GC root segment | fiber 段栈; 迁出/回收时消费 |
| `src/compiler/evaluator_eval_flat.cpp:1398` | `thread_local bool t_tw_stw_owner = false;` | GC collector state | 仅 STW 收集线程置位; 离开 epoch 复位 |
| `src/compiler/evaluator_eval_flat.cpp:1401` | `thread_local int t_tw_plain_park_depth = 0;` | GC safepoint state | park 嵌套深度 |
| `src/compiler/evaluator_eval_flat.cpp:1402` | `thread_local bool t_tw_plain_parked = false;` | GC safepoint state | plain 段 park 握手标志; 随线程 safepoint 生命周期 |
| `src/compiler/evaluator_eval_flat.cpp:1403` | `thread_local bool t_tw_plain_body_parked = false;` | GC safepoint state | plain body park 握手标志 |
| `src/compiler/evaluator_eval_flat.cpp:1406` | `thread_local TwRootSet* t_tw_park_fiber_set = nullptr;` | GC safepoint state | park 期间当前 fiber 段指针 |
| `src/compiler/evaluator_eval_flat.cpp:1407` | `thread_local int t_tw_park_outer_code = 0;` | GC safepoint state | park 外层返回码 |
| `src/compiler/evaluator_eval_flat.cpp:1412` | `thread_local std::uint32_t t_tw_pending_poll = 0;` | GC poll scalar | safepoint 轮询计数; 与 Evaluator 状态无关 |
| `src/compiler/evaluator_eval_flat.cpp:1417` | `thread_local std::uint64_t t_gc_budget_poll_tick = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_eval_flat.cpp:1420` | `thread_local bool t_budget_force_reclaim = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:1423` | `thread_local bool t_inject_badalloc_on_reclaim = false;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_eval_flat.cpp:1424` | `thread_local std::uint64_t t_gc_budget_force_sample_us = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:1760` | `thread_local TwMeter5066 tls_tw_meter_5066;` | owner-keyed meter | Evaluator* + owner_instance 校验; flush 校验 expected owner |
| `src/compiler/evaluator_eval_flat.cpp:1829` | `thread_local TwMetaCache5066 tls_tw_meta_5066;` | owner-keyed cache | instance_id + cid + epoch 校验; 顶层 eval 清空 |
| `src/compiler/evaluator_eval_flat.cpp:1920` | `thread_local bool tls_inline_package_arm = false;` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/compiler/evaluator_eval_flat.cpp:1921` | `thread_local std::uint16_t tls_inline_package_id = 0;` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/compiler/evaluator_eval_flat.cpp:2871` | `thread_local bool t_tw_blocked_wait_collect = false;` | GC/context state | 线程/fiber 执行上下文状态; 由 safepoint/segment 生命周期管理 |
| `src/compiler/evaluator_eval_flat.cpp:2875` | `thread_local bool t_tw_blocked_wait_keep_pairs = false;` | GC/context state | 线程/fiber 执行上下文状态; 由 safepoint/segment 生命周期管理 |
| `src/compiler/evaluator_eval_flat.cpp:4602` | `thread_local std::optional<aura::diag::Diagnostic> pending_apply_diagnostic;` | transient park | 每次原语调用前清空, consume 即 reset; 不跨 eval 持有 |
| `src/compiler/evaluator_eval_flat.cpp:4620` | `// Common case is an empty park: one thread_local check, no name compare.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:5365` | `thread_local ClosureTagsTls5933 tls_closure_tags_5933{};` | owner-keyed cache | instance (Evaluator id) 不匹配即清空 |
| `src/compiler/evaluator_eval_flat.cpp:5406` | `thread_local std::vector<LinearBorrowRecord> tls_linear_borrows_5935;` | scope-keyed state | 记录 flat/generation/cell/env; scope 结束与顶层 eval 清空 |
| `src/compiler/evaluator_eval_flat.cpp:6416` | `thread_local std::vector<LegacyMacroFrame4775> t_legacy_macro_frames_4775;` | scope-keyed stack | LegacyMacroFrameGuard4775 RAII push/pop; 仅当前动态作用域 |
| `src/compiler/evaluator_eval_flat.cpp:6920` | `// one thread_local load and the original in-place path runs.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:8865` | `// #2650 / #2649: not pure thread_local either — stackful ucontext` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:8882` | `// thread_local is safe even under stackful fibers: the arm bracket` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:8905` | `thread_local FloatLocalArmStack g_float_local_arm;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:9114` | `thread_local SetCellSite5066 tls_set_cell_5066[16];` | owner-keyed cache | flat_uid + env + top_gen + cells_n 校验 |
| `src/compiler/evaluator_eval_flat.cpp:9115` | `thread_local std::uint32_t tls_set_cell_next_5066 = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_eval_flat.cpp:9146` | `thread_local std::array<TopCellSite5066, kTopCellCacheSize6073> tls_top_cell_var_5066{};` | owner-keyed cache | flat_uid + sym 索引 + top_gen/flat_gen 校验 |
| `src/compiler/evaluator_eval_flat.cpp:9168` | `thread_local std::array<CallClosureSite5838, 64> tls_call_closure_5838{};` | owner-keyed cache | flat_uid + call_id + top_gen/flat_gen 校验; 顶层 eval 清空 |
| `src/compiler/evaluator_eval_flat.cpp:9183` | `thread_local CallEnvPool5838 tls_call_env_pool_5838;` | execution-context pool | 每个 lease 经 reset_for_delegated_call 重设 owner_/pool/arena_frame_id; 释放时 release_call_frame_refs |
| `src/compiler/evaluator_eval_flat.cpp:9201` | `thread_local std::uint32_t tls_hot_arg_depth_5838 = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_eval_flat.cpp:9268` | `thread_local std::array<PrimCallSite5066, kPrimCallCacheSize6073> tls_prim_call_5066{};` | owner-keyed cache | flat_uid + node + top_gen/flat_gen 校验 |
| `src/compiler/evaluator_eval_flat.cpp:9270` | `thread_local FastISite tls_fast_i_5066[16];` | owner-keyed cache | flat pointer + flat_uid + flat_gen 三重校验 (FastISite) |
| `src/compiler/evaluator_eval_flat.cpp:9271` | `thread_local int tls_fast_i_n_5066 = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:9272` | `thread_local const aura::ast::FlatAST* tls_fast_flat_5066 = nullptr;` | scoped execution cache | FastFlatScope5066 RAII 保存/恢复 per-eval flat 指针 |
| `src/compiler/evaluator_eval_flat.cpp:9276` | `thread_local std::uint8_t tls_fast_keep_5304[16] = {};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:9287` | `thread_local const Invar5304* tls_invar_p_5304 = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:9288` | `thread_local int tls_invar_n_5304 = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:9300` | `thread_local const VecRef5304* tls_vecref_p_5304 = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:9301` | `thread_local int tls_vecref_n_5304 = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:9304` | `thread_local bool tls_structural_miss_5304 = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:9335` | `thread_local const ExtCall5699* tls_extcall_p_5699 = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:9336` | `thread_local int tls_extcall_n_5699 = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:9338` | `thread_local std::atomic<std::uint64_t>* tls_extcall_counter_5699 = nullptr;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_eval_flat.cpp:10806` | `thread_local AccelLatch5066 tls_accel_latch_5066;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:11632` | `// pre-overlay cell. One thread_local load (the fiber test above is the` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:13585` | `// in the overlay's private cell (one thread_local load` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:14222` | `thread_local ContextLocal<ModuleCaptureShare> share_cache;` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/compiler/evaluator_eval_flat.cpp:14460` | `static thread_local VarResSite5066 tls_var_res_5066[128];` | owner-keyed cache | name_res_uid + node + sym 索引, 记录 flat_gen/uid |
| `src/compiler/evaluator_eval_flat.cpp:15561` | `static thread_local int t_ws_inline_retry_5477 = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_eval_flat.cpp:17292` | `thread_local HygMemoTls5532 tls_hyg_memo_5532;` | owner-keyed cache | flat_uid + flat pointer + site/epoch/body_id/expand 校验 |
| `src/compiler/evaluator_eval_flat.cpp:18612` | `// Issue #991: thread_local counters (shared Evaluator, multi-worker).` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_eval_flat.cpp:18613` | `thread_local std::size_t t_last_auto_gc_eval_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_eval_flat.cpp:18614` | `thread_local std::string t_last_warn_level;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_eval_flat.cpp:18821` | `static thread_local std::uint32_t eval_visit_poll_tick = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_fiber_mutation.cpp:304` | `// definition is here so the thread_local variable is in` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:305` | `// exactly one TU. Each fiber has its own stack (thread_local` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:307` | `// they share the thread's thread_local; the stack is` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:313` | `// `g_main_thread_stack` is a thread_local fallback for` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:317` | `thread_local std::vector<aura::compiler::Evaluator::MutationCheckpoint>` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:319` | `thread_local std::vector<aura::compiler::Evaluator::YieldBoundaryCheckpoint>` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:321` | `thread_local void* aura::compiler::Evaluator::g_current_fiber_void;` | GC/context state | 线程/fiber 执行上下文状态; 由 safepoint/segment 生命周期管理 |
| `src/compiler/evaluator_fiber_mutation.cpp:323` | `thread_local std::uint64_t aura::compiler::Evaluator::tls_fiber_mint_override_ = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:379` | `// previous thread_local Evaluator* pointer). When fiber:spawn` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:386` | `thread_local std::vector<aura::compiler::Evaluator*> g_yield_hook_stack;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:396` | `thread_local aura::compiler::Evaluator* g_query_evaluator = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:398` | `// that run on worker threads (g_query_evaluator is thread_local).` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:424` | `static thread_local const std::uint64_t token = [] {` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:677` | `thread_local std::vector<aura::ast::FlatAST::StableNodeRef> out;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:1392` | `// of a single thread_local pointer.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:1410` | `// of a single thread_local pointer.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:1458` | `// depth slot for MutationBoundaryGuard. thread_local nested map keyed by` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:1474` | `thread_local int null_slot = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_fiber_mutation.cpp:1480` | `// thread_local unique_ptr auto-deletes the Slot on thread exit;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:1484` | `thread_local std::unique_ptr<Slot> slot = std::make_unique<Slot>();` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_fiber_mutation.cpp:1498` | `thread_local int g_eval_current_shared_pin_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_fiber_mutation.cpp:1517` | `thread_local std::uint64_t g_parallel_task_region_key = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:1518` | `thread_local std::uint64_t g_parallel_task_cone_mask = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:1586` | `// Issue #1133: thread_local may be null on worker threads spawned` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:1836` | `// worker thread's g_query_evaluator (thread_local) and` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:2877` | `thread_local QuiescentResumeCache tls_qcache{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:3460` | `thread_local std::uint64_t tls_spawn_body_cid = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:3737` | `thread_local std::optional<aura::core::TransactionGuard> g_orch_agent_body_tx{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:3749` | `thread_local OrchSoftTxState g_orch_soft_tx_state{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:3751` | `thread_local std::uint8_t g_orch_body_acq_deny = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:3753` | `thread_local int g_orch_soft_boundary_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_fiber_mutation.cpp:3758` | `thread_local Evaluator* g_orch_soft_boundary_ev = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:4093` | `// module is linked. Holds the RAII scope in a thread_local so the` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:4097` | `thread_local std::unique_ptr<Evaluator::TenantScope> g_fiber_tenant_scope{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:4101` | `thread_local std::uint64_t g_fiber_prev_quota_tenant{0};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:4102` | `thread_local bool g_fiber_quota_tenant_bound{false};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_gc.cpp:152` | `thread_local std::uint64_t t_gc_sweep_closure_hi = 0;` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/compiler/evaluator_gc.cpp:5139` | `thread_local PairTlabTls5740 tls_pair_tlab_5740{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_mutation_boundary.cpp:157` | `static thread_local aura::compiler::Evaluator::MutationBoundaryGuard* g_tls_outermost_guard =` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_mutation_boundary.cpp:198` | `static thread_local bool g_tls_mutation_audit_wal_precommitted = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_mutation_boundary.cpp:202` | `static thread_local std::size_t g_tls_nested_hot_cone_from = ~std::size_t{0};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_mutation_boundary.cpp:309` | `static thread_local bool (*g_tls_test_recover_fn)(void* ctx) noexcept = nullptr;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_mutation_boundary.cpp:310` | `static thread_local void* g_tls_test_recover_ctx = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_mutation_boundary.cpp:1655` | `static thread_local bool t_heap_auto_guard_admit_4908 = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_mutation_boundary.cpp:3846` | `thread_local std::uint64_t id = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_mutation_boundary.cpp:3856` | `thread_local int g_region_published_shard = -1;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_mutation_boundary.cpp:3857` | `thread_local bool g_region_occ_adopted = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_mutation_boundary.cpp:4389` | `// The depth is shared (static thread_local) so` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_mutation_boundary.cpp:4417` | `// Issue #236 / #1746 / #3552: thread_local depth counter keyed by` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_mutation_boundary.cpp:9005` | `thread_local std::uint64_t g_tg_region_key = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_primitives_agent.cpp:250` | `// therefore flaked ~30% of runs. The thread_local engine still satisfies` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_primitives_agent.cpp:253` | `thread_local std::mt19937 rng{5489u};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_primitives_agent.cpp:5428` | `// thread_local handle for concurrent-enter. None of those` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_primitives_bytes.cpp:291` | `static thread_local std::array<BytesFastResolveEntry, 32> fast_cache{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_primitives_fiber_cow.cpp:85` | `// env read path loads this thread_local once and touches the registry` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_primitives_fiber_cow.cpp:253` | `thread_local std::uint32_t t_fiber_cow_overlay_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_primitives_messaging.cpp:159` | `thread_local std::int64_t s_tls_fiber_body_id = 0;` | GC/context state | 线程/fiber 执行上下文状态; 由 safepoint/segment 生命周期管理 |
| `src/compiler/evaluator_primitives_messaging.cpp:500` | `// relock around the wait. A bare thread_local either lost the pointer` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_primitives_messaging.cpp:615` | `thread_local bool s_tls_in_fiber_body = false;` | GC/context state | 线程/fiber 执行上下文状态; 由 safepoint/segment 生命周期管理 |
| `src/compiler/evaluator_primitives_messaging.cpp:622` | `thread_local bool s_tls_cli_body_solo = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_primitives_messaging.cpp:774` | `// fibers on ONE OS thread, so they share this thread_local. The old` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_primitives_messaging.cpp:1287` | `// is thread_local and a park may resume the fiber on another worker.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_primitives_messaging.cpp:3102` | `// fiber's stack frame, not in thread_local state.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_primitives_messaging.cpp:3105` | `// thread_local state belongs to the worker, so the` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_primitives_messaging.cpp:3139` | `// before any yield. Re-reading thread_local g_current_fiber` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_primitives_mutate.cpp:178` | `thread_local int g_evo_depth_4910 = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_primitives_mutate.cpp:1036` | `static thread_local bool pending = false;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_primitives_obs_jit.cpp:2446` | `static thread_local std::vector<std::int64_t> values;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_primitives_obs_jit.cpp:2468` | `static thread_local std::vector<FlatHashTable*> owned;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_primitives_obs_jit.cpp:2469` | `static thread_local std::array<std::vector<std::int64_t>, 8> group_values;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_security.cpp:1086` | `static thread_local bool redirecting = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_typecheck.cpp:110` | `static thread_local int depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_typecheck.cpp:2584` | `thread_local bool g_commit_cs_truncated_inject_pending = false;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/ffi_hot_path.hh:37` | `inline thread_local std::uint64_t t_render_effect_token = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ffi_hot_path.hh:38` | `inline thread_local std::uint64_t t_render_effect_fiber = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ffi_hot_path.hh:42` | `inline thread_local std::uint64_t t_render_effect_tenant = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ffi_hot_path.hh:43` | `inline thread_local std::uint64_t t_render_effect_fiber_override = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ffi_hot_path.hh:44` | `inline thread_local bool t_render_effect_fiber_override_set = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ffi_primitives_impl.cpp:156` | `thread_local std::array<ExtHostBinding, kExtHostBindingStackMax> t_ext_host_stack{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ffi_primitives_impl.cpp:157` | `thread_local std::size_t t_ext_host_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/ffi_primitives_impl.cpp:161` | `thread_local const void* t_ext_lookup_owner = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ffi_primitives_impl.cpp:162` | `thread_local std::uint64_t t_ext_lookup_gen = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ffi_primitives_impl.cpp:163` | `thread_local ExtHostBinding t_ext_lookup_binding{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ffi_primitives_impl.cpp:168` | `thread_local ExtHostBinding t_ext_implicit_binding{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ffi_primitives_impl.cpp:169` | `thread_local std::uint64_t t_ext_implicit_gen = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ffi_primitives_impl.cpp:170` | `thread_local bool t_ext_implicit_valid = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ffi_primitives_impl.cpp:293` | `thread_local int g_ext_string_mode = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ffi_primitives_impl.cpp:294` | `thread_local std::string g_ext_text;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ffi_primitives_impl.cpp:338` | `thread_local ExtOffloadCall* g_ext_call = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ffi_primitives_impl.cpp:340` | `thread_local bool g_ext_no_host = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ffi_primitives_impl.cpp:568` | `thread_local ExtCallRoots* t_ext_roots = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/frame_budget.hh:92` | `inline thread_local int t_budget_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/frame_budget.hh:93` | `inline thread_local std::uint64_t t_enter_ns = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/frame_budget.hh:94` | `inline thread_local std::uint64_t t_deadline_ns = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/frame_budget.hh:171` | `inline thread_local bool t_present_degrade = false;` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/compiler/gc_coord_scope.h:189` | `thread_local Scope* cur = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/hot_update_registry.cpp:64` | `thread_local int g_soft_reemit_boundary_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/hotness.cpp:45` | `static thread_local TlsCache cache;` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/compiler/ir_cache_boundary_restamp.hh:20` | `thread_local std::vector<std::string> names;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ir_cache_boundary_restamp.hh:39` | `thread_local std::vector<IrCacheBoundaryRestampHook> stack;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ir_executor.ixx:251` | `// thread_local, which stranded the deopt-resume target when the frame` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ir_executor_impl.cpp:572` | `// context; the thread_local is only the cached context pointer.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ir_inflight_roots.hh:51` | `inline thread_local std::vector<Provider> g_providers;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ir_soa.ixx:1024` | `thread_local IRFunctionSoA* fn = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ir_soa.ixx:1028` | `thread_local std::uint32_t streak = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/jit_disk_cache.cpp:43` | `thread_local std::uint32_t t_disk_cache_mu_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/jit_typed_mutation_stats.h:61` | `inline thread_local int g_dirty_pipeline_tls_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/jit_typed_mutation_stats.h:62` | `inline thread_local std::uint64_t g_tls_dirty_pipeline_skips = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/jit_typed_mutation_stats.h:63` | `inline thread_local std::uint64_t g_tls_dirty_pipeline_runs = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/lock_order_audit.h:392` | `inline thread_local std::uint32_t g_depth[static_cast<std::uint8_t>(Level::kCount)] = {};` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/locked_string_heap.hh:831` | `static thread_local std::array<TlsEntry, 4> tls{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/lowering_impl.cpp:55` | `static thread_local LowerSoAEmitSnapshot g_last_soa_snapshot;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/lowering_impl.cpp:58` | `static thread_local LoweringObservabilityHooks g_lowering_hooks{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/lowering_impl.cpp:2836` | `// Issue #896 Phase 2: generation-stamped thread_local cache so` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/lowering_impl.cpp:2869` | `static thread_local Cache cache;` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/compiler/lowering_impl.cpp:2989` | `static thread_local RegionPassDone region_done;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/macro_expansion.cpp:3058` | `static thread_local bool s_warned_this_call = false;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/mark_all_owner_clear.hh:11` | `thread_local bool flag = false;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/messaging_bridge_impl.cpp:48` | `thread_local bool t_offload_private_eval = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/messaging_bridge_impl.cpp:51` | `thread_local bool t_stats_registration_suppressed = false;` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/compiler/mutate_dispatch.hh:105` | `inline thread_local std::uint64_t g_mutate_guard_acquire_gen{0};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/mutate_type_gate.hh:109` | `static thread_local ThreadOverride state;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/mutation_concurrency_health.hh:244` | `inline thread_local MutationConcurrencyHealthSnapshot g_health_admit_override_storage{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/mutation_concurrency_health.hh:245` | `inline thread_local bool g_health_admit_override_armed = false;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/mutation_hold_budget.h:211` | `thread_local std::uint64_t key = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/mutation_hold_budget.h:231` | `thread_local std::uint64_t host = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/mutation_hold_budget.h:268` | `thread_local const char* slot = nullptr;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/mutation_hold_budget.h:417` | `// Cross-fiber cancel note: g_current_fiber is thread_local; the` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ownership_escape_lowering_gate.h:147` | `extern thread_local EscapeGateKey current_escape_key;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ownership_rebind.cpp:196` | `thread_local std::vector<OwnershipRebindNodeId> scratch;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/pass_pipeline_core.ixx:380` | `inline thread_local int g_pipeline_hotpath_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/pass_pipeline_core.ixx:381` | `inline thread_local std::uint64_t g_pipeline_mutation_epoch = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/root_remap_pass.ixx:98` | `// Not thread_local: module import into non-PIC issue-test executables +` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/runtime_ssot.cpp:120` | `thread_local TlsPairBump tls_pair_bump{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/runtime_ssot.cpp:136` | `thread_local TlsPairIds tls_pair_ids{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/runtime_ssot.cpp:295` | `thread_local int t_fiber_body_depth = 0;` | GC/context state | 线程/fiber 执行上下文状态; 由 safepoint/segment 生命周期管理 |
| `src/compiler/runtime_ssot.cpp:297` | `thread_local int t_fiber_body_parked = 0;` | GC/context state | 线程/fiber 执行上下文状态; 由 safepoint/segment 生命周期管理 |
| `src/compiler/runtime_ssot.cpp:298` | `thread_local bool t_sweep_gate_owner = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/runtime_ssot.cpp:309` | `thread_local bool t_fiber_body_walk_certified = false;` | GC/context state | 线程/fiber 执行上下文状态; 由 safepoint/segment 生命周期管理 |
| `src/compiler/runtime_ssot.cpp:310` | `thread_local bool t_fiber_body_uncertified = false;` | GC/context state | 线程/fiber 执行上下文状态; 由 safepoint/segment 生命周期管理 |
| `src/compiler/runtime_ssot.cpp:435` | `thread_local const std::size_t idx =` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/runtime_ssot.cpp:768` | `thread_local JitPairClaim tls_jit_pair_ids;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/runtime_ssot.cpp:862` | `thread_local PairRootCtx t_pair_roots_thread;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/runtime_ssot.cpp:863` | `thread_local PairRootCtx* t_pair_roots_cur = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/runtime_ssot.cpp:894` | `thread_local ThreadRootGuard t_pair_roots_guard;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/runtime_ssot.cpp:1577` | `thread_local std::int64_t t_hash_mutate_stack[8];` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/runtime_ssot.cpp:1578` | `thread_local int t_hash_mutate_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/runtime_ssot.cpp:1607` | `thread_local std::array<std::uint8_t, 8> t_vector_mutate_stack{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/runtime_ssot.cpp:1608` | `thread_local int t_vector_mutate_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/security_capabilities.h:205` | `static thread_local int depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/service.ixx:234` | `static thread_local EvalMutexWaitTls t_eval_mutex_wait_tls;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/service.ixx:569` | `// linear / lock / top-cell wires with &evaluator_. A thread_local stack` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/service.ixx:573` | `inline thread_local std::vector<aura::compiler::Evaluator*> g_linear_hook_eval_stack;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/service.ixx:574` | `static thread_local std::vector<aura::compiler::Evaluator*> g_lock_hook_eval_stack;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/service.ixx:730` | `static thread_local JitToEvalCache6009 state;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/service.ixx:2304` | `// Issue #984: clear thread_local lowering hooks on reset so a` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/service.ixx:7124` | `thread_local const bool reset_suppressed = [] {` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/compiler/service.ixx:7129` | `thread_local std::unique_ptr<aura::jit::AuraJIT> jit;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/service.ixx:7130` | `thread_local std::unordered_map<std::string, CachedCode_> code_cache;` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/compiler/service.ixx:7643` | `// never a half-written one. One thread_local load when no overlay is` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/service.ixx:8369` | `static thread_local TwTierState4682 state;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/service.ixx:8932` | `static thread_local std::array<TwFast4682, 64> tw_fast_4682;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/service.ixx:9798` | `static inline thread_local std::uint32_t retired_resolve_depth_ = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/service.ixx:15972` | `// install sets thread_local hooks; clear must be called on session` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/service_ctor.cpp:427` | `thread_local char buf[1536];` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/service_dirty.cpp:302` | `static thread_local int t_flushing = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/service_exec_jit.cpp:225` | `thread_local JitDeoptHostState t_jit_deopt_host;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/service_exec_jit.cpp:301` | `thread_local int t_jit_osr_busy = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/shape_profiler.cpp:346` | `thread_local TlsMergeState g_shape_tls_merge;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/spec_jit_controller.cpp:17` | `thread_local void* g_tls_storm_eval_context = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/subset_c.ixx:481` | `"thread_local", "true", "typeof", "typeof_unqual",` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/type_checker_impl.cpp:798` | `thread_local std::vector<std::uint32_t> g_adt_reverify_pending_tls;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/type_checker_impl.cpp:6417` | `thread_local const void* seeded_pass_engine_4682 = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/type_feedback.h:261` | `static thread_local Tls tls;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:112` | `inline thread_local void* g_tls_audit_commit_readiness_evaluator = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:964` | `inline thread_local std::vector<CompositeRequiredTypeId> g_composite_required_solved_pending{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:1180` | `inline thread_local bool g_tls_mid_fallback_refuse_se_emitted = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:1858` | `inline thread_local std::int32_t g_linear_ir_fastpath_boundary_depth_override{-1};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:2319` | `inline thread_local bool g_tls_outermost_persist_reject_needs_restore = false;` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/compiler/typed_mutation_audit.h:2355` | `inline thread_local bool g_tls_outermost_audit_rollback_needs_fail = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:2493` | `inline thread_local std::uint8_t g_tls_remount_latched_green_veto{0};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:3247` | `inline thread_local std::uint64_t g_tls_boundary_audit_mid = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:3248` | `inline thread_local bool g_tls_boundary_audit_noted = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:3250` | `inline thread_local std::uint64_t g_tls_boundary_audit_tenant = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:3268` | `inline thread_local std::uint32_t g_tls_boundary_target_node = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:3683` | `inline thread_local void* g_tls_stamp_last_look_tc = nullptr;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/typed_mutation_audit.h:3684` | `inline thread_local bool g_tls_stamp_last_look_rejected = false;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/typed_mutation_audit.h:3843` | `inline thread_local std::uint8_t g_tls_deferred_outermost_green_would_allow{0};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:3844` | `inline thread_local std::uint8_t g_tls_deferred_outermost_green_linear_ok{0};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:3855` | `inline thread_local std::uint64_t g_tls_deferred_outermost_green_invalidate_gen{0};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:3856` | `inline thread_local std::uint64_t g_tls_deferred_outermost_green_live_goals{0};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:3857` | `inline thread_local std::uint64_t g_tls_deferred_outermost_green_fp{0};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:3858` | `inline thread_local std::uint64_t g_tls_deferred_outermost_green_linear_roots{0};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:3859` | `inline thread_local std::uint64_t g_tls_deferred_outermost_green_mid{0};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:5032` | `inline thread_local std::uint64_t g_tls_composite_batch_join_mid = 0;` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/compiler/typed_mutation_audit.h:5136` | `inline thread_local std::uint64_t g_tls_enforcement_link_mid = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:5137` | `inline thread_local EnforcementLinkKind g_tls_enforcement_link = EnforcementLinkKind::None;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:5199` | `inline thread_local std::uint64_t g_tls_reemit_captured_session_mid = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:5252` | `inline thread_local std::uint64_t g_tls_invariant_deny_se_mid = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:5266` | `inline thread_local const char* g_tls_boundary_deny_op = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:5287` | `inline thread_local const char* g_tls_last_boundary_deny_op = nullptr;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/typed_mutation_audit_hooks.cpp:102` | `thread_local EscapeGateKey current_escape_key{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/user_arity.hh:9` | `// thread_local so the tree-walker TU and the IR interpreter TU share it.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/user_arity.hh:22` | `inline thread_local std::string pending_user_arity_message;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/value_tags.h:578` | `thread_local EvalValueTag prev = EvalValueTag::Unknown;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/value_tags.h:579` | `thread_local std::uint32_t run = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/worker_tlab_context.hh:127` | `static thread_local Holder holder;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/arena.ixx:355` | `thread_local const std::uint64_t tag = next.fetch_add(1, std::memory_order_relaxed);` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/arena.ixx:5536` | `// Issue #3633: drain the pass's covered-old probe (thread_local,` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/arena_auto_policy_stats.h:57` | `inline thread_local int g_render_hotpath_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/core/ast.ixx:6740` | `// (or children_safe) over raw children() / thread_local` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/ast.ixx:13254` | `// Also pins the underlying PCV storage in a thread_local SafePCVSpan` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/ast.ixx:13265` | `thread_local SafePCVSpan<NodeId> pin_keep;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/ast.ixx:13267` | `thread_local std::vector<StableNodeRef> buf;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/boot_timing.hh:109` | `static thread_local std::vector<ModuleFrame> stack;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/cpp26_contract_stats.h:300` | `static thread_local std::uint32_t n = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/escape_analysis.hh:438` | `thread_local std::uint32_t sample_tick = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/core/escape_analysis.hh:679` | `inline thread_local std::uint64_t tls_current_site_key = 0;` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/core/escape_analysis.hh:680` | `inline thread_local const char* tls_current_site_label = "";` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/core/fiber_context.cpp:3` | `// The pointer the running thread caches is the ONLY thread_local here; the` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/fiber_context.cpp:15` | `thread_local Context* t_ctx_cur = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/fiber_context.cpp:16` | `thread_local Context* t_ctx_plain_view = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/fiber_context.cpp:21` | `// early. A raw thread_local pointer is NOT destroyed at thread exit, so` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/fiber_context.cpp:26` | `thread_local gsl::owner<Context*> t_ctx_plain = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/fiber_context.cpp:30` | `thread_local std::vector<Context*> t_ctx_prev;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/fiber_context.cpp:43` | `thread_local int t_ctx_slot = -1;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/core/fiber_context.cpp:76` | `thread_local PlainContextOwner t_ctx_plain_owner;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/fiber_context.cpp:85` | `// thread (a thread_local with a non-trivial destructor is only` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/fiber_context.hh:10` | `// thread_local strands (or corrupts) the value.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/fiber_context.hh:13` | `// created at spawn, and a thread_local CACHED POINTER to the segment the` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/fiber_context.hh:17` | `// threads keep exact thread_local semantics.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/fiber_context.hh:19` | `// Only the pointer is thread_local; the values never move between threads,` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/fiber_context.hh:48` | `// The field comments name the thread_local each one replaced.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/fiber_context.hh:184` | `// thread_local) so it follows a scheduler fiber across a steal.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/fiber_context.hh:252` | `// thread_local would be duplicated per module TU under GCC module linkage,` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/fiber_context.hh:254` | `extern thread_local Context* t_ctx_cur;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/fiber_context.hh:259` | `extern thread_local Context* t_ctx_plain_view;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/gc_hooks.h:114` | `inline thread_local bool t_gc_safepoint_owner = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/gc_hooks.h:1582` | `// resume on another worker; a bare thread_local then either loses the` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/gc_pause_trace.hh:151` | `thread_local CycleContext ctx{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/moving_cover_probe.h:5` | `// rewrites (densify-key hit) into a thread_local scratch vector; the` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/moving_cover_probe.h:12` | `// thread_local + last-call semantics (#2376 pattern): cleared at pass` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/moving_cover_probe.h:25` | `inline thread_local std::vector<void*> t_covered_old;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/panic_checkpoint_raii.ixx:83` | `// needing a thread_local "current evaluator" pointer.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/perf_obs.hh:11` | `//     thread_local destructors at process exit.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/perf_obs.hh:424` | `thread_local TlsAllocSlot slot;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/core/perf_obs.hh:512` | `thread_local AllocSiteTrampolineGuard* head = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/perf_obs.hh:692` | `static thread_local FiberBlockCache cache;` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/core/persistent_child_vector.hh:246` | `// fiber's context instead of a thread_local.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/persistent_child_vector.hh:764` | `thread_local TlsFreelist fl;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/persistent_child_vector.hh:770` | `thread_local char tls_token{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/persistent_child_vector.hh:900` | `// use thread_local last-hit flag set in make_from_tls_or_new).` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/persistent_child_vector.hh:902` | `thread_local bool hit = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/provenance_tracker.hh:539` | `inline thread_local int s_linear_enforce_boundary_strict_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/core/region_heap.hh:358` | `inline thread_local volatile bool region_tls_holder_dead = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/region_heap.hh:361` | `static thread_local RegionTlsHolder holder;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/request_arena.hh:504` | `thread_local RequestArenaStack s;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/request_arena.hh:509` | `thread_local RequestArenaStack* ptr = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/runtime_config.hh:167` | `thread_local std::shared_ptr<const Snapshot> held;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/runtime_config.hh:168` | `thread_local std::uint64_t held_generation = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/security_event_wal.hh:1106` | `static thread_local std::uint64_t n = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/sharded_counter.h:86` | `static thread_local std::size_t idx = claim_shard();` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/zero_copy_output.hh:175` | `// Process-local default frame arena for present_batch (thread_local for fiber safety).` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/core/zero_copy_output.hh:177` | `static thread_local FrameBumpArena arena;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/orch/agent_scope.h:497` | `// Issue #3366: HardDeny thread_local handle. NOT pushed to` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/parser/parser_impl.cpp:567` | `thread_local int t_qq_level_4760 = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/fiber.cpp:218` | `thread_local Fiber* g_current_fiber = nullptr;` | GC/context state | 线程/fiber 执行上下文状态; 由 safepoint/segment 生命周期管理 |
| `src/serve/fiber.cpp:251` | `thread_local WorkerContext* g_worker_ctx = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/fiber.cpp:729` | `thread_local std::size_t g_host_eval_c_stack_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/serve/fiber.cpp:730` | `thread_local std::size_t g_host_env_lookup_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/serve/fiber.cpp:2106` | `// thread_local current_fiber pointer so the` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/fiber.cpp:2273` | `// swapcontext does not reliably round-trip thread_local under` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/fiber.cpp:3048` | `// Re-reading the thread_local g_current_fiber after a BlockingIO` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/fiber.h:154` | `// during work-steal (thief thread must not read thread_local).` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/fiber.h:396` | `// The worker saves its own loop context via thread_local.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/fiber.h:401` | `// Static — uses thread_local g_worker_ctx.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/fiber.h:1418` | `// thread_local, so a fiber that migrates between threads` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/fiber.h:1451` | `// Stackful ucontext fibers share one OS thread; a thread_local depth` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/fiber.h:2005` | `// Fiber::resume() to update the Evaluator's thread_local` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/serve/fiber.h:2096` | `extern thread_local WorkerContext* g_worker_ctx;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/fiber.h:2102` | `extern thread_local Fiber* g_current_fiber;` | GC/context state | 线程/fiber 执行上下文状态; 由 safepoint/segment 生命周期管理 |
| `src/serve/fiber.h:2115` | `// thread_local (non-fiber CompilerService / test paths).` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/multi_fiber_mailbox.h:301` | `// residual) is a thread_local load — no extra atomics (AC3).` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/multi_fiber_mailbox.h:503` | `inline thread_local std::string_view g_mf_mailbox_starve_note_scope{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/multi_fiber_mailbox.h:1301` | `inline thread_local std::uint64_t g_recv_boundary_reject_window{0};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/multi_fiber_mailbox.h:1409` | `// Happy path: inject==None and no target fiber → thread_local only.` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/serve/multi_fiber_mailbox.h:1422` | `// AC3: happy path — no inject, no target. Single thread_local load.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/multi_fiber_mailbox.h:1505` | `inline thread_local std::string_view g_mf_mailbox_bp_note_scope{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/multi_fiber_mailbox.h:1508` | `inline thread_local std::uint64_t g_mf_mailbox_bp_note_sender{0};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/multi_fiber_mailbox.h:1512` | `inline thread_local bool g_mf_mailbox_bp_suppress_process_bucket{false};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/multi_fiber_mailbox.h:1515` | `inline thread_local bool g_mf_mailbox_bp_self_noted{false};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/multi_fiber_mailbox.h:1873` | `// inject, no target) is thread_local only.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/serve_async.cpp:892` | `// GC hooks for this scheduler. The record_alloc thread_local is set only on` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/serve_async.cpp:894` | `// thread_local in run_serve_async: other threads still see a null collector.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/serve_async.cpp:946` | `// this specific scheduler. We use a thread_local indirection:` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/serve_async.cpp:947` | `// set a thread_local gc_collector_ptr, then have the hook` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/serve_async.cpp:950` | `thread_local aura::serve::GCCollector* tls_gc_collector = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/steal_safety.h:440` | `inline thread_local MailboxDeliveryInject g_mailbox_delivery_inject{MailboxDeliveryInject::None};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/steal_safety.h:471` | `inline thread_local void (*g_steal_safety_between_clear_and_hard_and_hook)() noexcept = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/worker.cpp:27` | `thread_local bool t_worker_alt_stack = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/worker.cpp:28` | `thread_local std::array<char, 64 * 1024> t_worker_alt_stack_buf{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/worker.cpp:968` | `// Issue #970: thread_local RNG — std::rand() is not` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/worker.cpp:970` | `thread_local std::mt19937 rng{std::random_device{}() ^` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
