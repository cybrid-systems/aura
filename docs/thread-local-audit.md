# Thread-Local 状态审计(#6137)

本清单由 `python3 scripts/tools/audit_thread_local.py` 从 `src/` 自动生成,
逐项标注用途分类与所有者/生命周期结论。缓存类 TLS 的 owner 校验规则
(`Evaluator instance_id` / `FlatAST name_res_uid` / `epoch`)与回归测试见
`tests/compiler/test_tls_context_isolation.cpp`。

- 总数: **483** 处 `thread_local`
- 分类: GC collector state=1, GC poll scalar=1, GC root segment=2, GC root segment pointer=1, GC/context state=12, cache/memo=23, execution-context pool=1, owner-keyed cache=10, owner-keyed meter=2, scalar/transient=77, scope-keyed stack=1, scope-keyed state=1, scoped execution cache=2, thread-local state=348, transient park=1

## 重点绑定(本次审计确认)

| 状态 | 分类 | 结论 |
| --- | --- | --- |
| `tls_apply_meter` | owner-keyed meter | Evaluator* + instance_id 校验; 跨 Evaluator 重置 (bind_apply_meter) |
| `tls_tw_meter` | owner-keyed meter | Evaluator* + owner_instance 校验; flush 校验 expected owner |
| `tls_fast_i` | owner-keyed cache | flat pointer + flat_uid + flat_gen 三重校验 (FastISite) |
| `tls_fast_flat` | scoped execution cache | FastFlatScope RAII 保存/恢复 per-eval flat 指针 |
| `tls_tw_meta` | owner-keyed cache | instance_id + cid + epoch 校验; 顶层 eval 清空 |
| `tls_set_cell` | owner-keyed cache | flat_uid + env + top_gen + cells_n 校验 |
| `tls_top_cell_var` | owner-keyed cache | flat_uid + sym 索引 + top_gen/flat_gen 校验 |
| `tls_call_closure` | owner-keyed cache | flat_uid + call_id + top_gen/flat_gen 校验; 顶层 eval 清空 |
| `tls_prim_call` | owner-keyed cache | flat_uid + node + top_gen/flat_gen 校验 |
| `tls_var_res` | owner-keyed cache | name_res_uid + node + sym 索引, 记录 flat_gen/uid |
| `tls_hyg_memo` | owner-keyed cache | flat_uid + flat pointer + site/epoch/body_id/expand 校验 |
| `tls_closure_tags` | owner-keyed cache | instance (Evaluator id) 不匹配即清空 |
| `tls_call_env_pool` | execution-context pool | 每个 lease 经 reset_for_delegated_call 重设 owner_/pool/arena_frame_id; 释放时 release_call_frame_refs |
| `tls_linear_borrows` | scope-keyed state | 记录 flat/generation/cell/env; scope 结束与顶层 eval 清空 |
| `t_legacy_macro_frames` | scope-keyed stack | LegacyMacroFrameGuard RAII push/pop; 仅当前动态作用域 |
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
| `src/bus/image.cpp:704` | `thread_local std::vector<std::byte> snapshot;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/bus/transport.cpp:65` | `thread_local int g_capture_fd = -1;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/bus/transport.cpp:66` | `thread_local std::vector<std::byte>* g_capture_bytes = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/agent_name_table.h:7` | `// service.ixx's direct include of serve/fiber.h (g_current_fiber thread_local` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/agent_name_table_fwd.h:9` | `// with service.ixx's direct include of serve/fiber.h via thread_local` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aot_host_abi.cpp:49` | `thread_local void* t_owner = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aot_host_abi.cpp:50` | `thread_local void* t_eval = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aot_host_abi.cpp:51` | `thread_local int t_eval_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/aot_host_abi.cpp:52` | `thread_local int t_collecting = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aot_host_abi.cpp:53` | `thread_local std::vector<HostFrame*> t_stack;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit.cpp:4633` | `// Issue #900: bound catchall cache (was unbounded thread_local map).` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/compiler/aura_jit.cpp:4635` | `static thread_local std::unordered_map<llvm::Function*, llvm::BasicBlock*>` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_bridge.cpp:1357` | `thread_local void* g_aot_register_owner_eval = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_bridge.cpp:1362` | `thread_local void* g_aot_reemit_owner_eval = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_bridge.cpp:2267` | `static thread_local int g_cross_eval_epoch_force_bump = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/aura_jit_bridge.cpp:2271` | `static thread_local int g_cross_eval_hard_owner_scoped_pref = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_bridge.cpp:3357` | `static thread_local int g_jit_prologue_deopt_sentinel = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_bridge.cpp:3395` | `static thread_local int g_jit_frame_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/aura_jit_bridge.cpp:3396` | `static thread_local int g_jit_depth_exceeded = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/aura_jit_bridge.cpp:3397` | `static thread_local int g_jit_depth_limit_hit = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/aura_jit_bridge.cpp:3398` | `static thread_local char g_jit_depth_message_buf[64];` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/aura_jit_bridge.cpp:4266` | `thread_local int t_auto_retry_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/aura_jit_runtime.cpp:774` | `static thread_local std::uint64_t g_tls_pair_l2_defuse_stamp = UINT64_MAX;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_runtime.cpp:5097` | `inline thread_local JitCacheHitRepublishTls g_cache_hit_republish;` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/compiler/aura_jit_runtime.cpp:5724` | `thread_local IrGateTls tls;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_runtime.cpp:5732` | `thread_local bool allow = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_runtime.cpp:6029` | `inline thread_local int64_t g_native_self_id = -1;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_runtime.cpp:6832` | `static thread_local int64_t g_tier_self_cell_idx = -1;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_runtime.cpp:6833` | `static thread_local int64_t g_tier_self_cell_word = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_runtime.cpp:6847` | `static thread_local bool g_runtime_reset_suppressed = false;` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/compiler/aura_jit_runtime.cpp:6988` | `static thread_local std::string tls;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_runtime.cpp:7005` | `static thread_local std::string tls;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_runtime.cpp:7278` | `inline thread_local PairSlot* t_pair_slot_free[kPairSlotFreeMax];` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/aura_jit_runtime.cpp:7279` | `inline thread_local std::uint32_t t_pair_slot_free_n = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/aura_jit_runtime.cpp:7398` | `static thread_local std::uint64_t allocs_a = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_runtime.cpp:7399` | `static thread_local std::uint64_t next_a = 0x40000u;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/aura_jit_runtime.cpp:7700` | `static thread_local std::uint32_t prim_call_sample_n = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_runtime.cpp:8362` | `// thread_local storage). Each fiber gets its own` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_runtime.cpp:8369` | `// pre-#195 thread_local version.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_runtime.cpp:8471` | `// thread_local g_ex_stack).` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_runtime.cpp:8568` | `static thread_local int display_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/aura_jit_runtime.cpp:9227` | `static thread_local StringSlotTlab tlab;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_runtime.cpp:9299` | `static thread_local std::string tls_ref;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_runtime.cpp:9317` | `static thread_local std::string tls_content;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/aura_jit_runtime.cpp:9597` | `// the old thread_local g_ex_stack.clear() with a call` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/castop_density_policy.hh:60` | `inline thread_local std::uint32_t t_density_decision_closed{0};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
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
| `src/compiler/dirty_propagation.ixx:617` | `inline thread_local std::vector<NodeId> t_last_type_cone_ast{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/dirty_propagation.ixx:620` | `inline thread_local std::vector<NodeId> t_mirror_owned_deps{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/dirty_propagation.ixx:638` | `inline thread_local std::vector<NodeId> t_residual_castop_ast{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/dirty_propagation.ixx:639` | `inline thread_local std::vector<NodeId> t_residual_castop_blocks{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/dirty_propagation.ixx:643` | `inline thread_local bool t_residual_castop_undermark_pending = false;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/dirty_propagation.ixx:656` | `inline thread_local std::uint64_t t_residual_castop_content_epoch{0};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/dirty_propagation.ixx:657` | `inline thread_local std::uint64_t t_residual_castop_write_epoch{0};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:655` | `static thread_local std::uint32_t sample_count = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator.ixx:3432` | `// thread_local depth below: Env::lookup / Env::lookup_cell_index load it` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:3434` | `// never opens an overlay pays exactly one thread_local read per env` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:3436` | `extern thread_local std::uint32_t t_fiber_cow_overlay_depth;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator.ixx:4127` | `static thread_local std::array<SymTlsEntry6075, kSymTlsSize> tls_sym{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:9167` | `// Once per eval_flat_body entry. thread_local sample counters stay here.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:10716` | `inline static thread_local const Evaluator* tls_cli_spawn_gate_owner_ = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:11410` | `// a fresh append. NOT thread_local — the (mutate:*) primitives go` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:11836` | `// bump. thread_local keeps the arming on the thread that armed it.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:11837` | `inline static thread_local bool fine_rollback_for_next_boundary_ = false;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator.ixx:11841` | `inline static thread_local bool heap_slot_quiet_for_next_boundary_ = false;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator.ixx:12806` | `// Issue #991: hot path uses thread_local copies (eval_flat);` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:13141` | `// thread_local state). Clearing it in ~Evaluator makes a stale release` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:13343` | `static thread_local int depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator.ixx:13475` | `inline static thread_local bool force_lightweight_checkpoint_for_next_boundary_ = false;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator.ixx:13479` | `inline static thread_local bool skip_heavy_checkpoint_for_next_boundary_ = false;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator.ixx:15413` | `static thread_local std::uint32_t sample_counter = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator.ixx:16218` | `static thread_local TlsArena tls;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:16331` | `static thread_local TlsSlab tls;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:22483` | `// The boundary is per-fiber (thread_local stack) so concurrent` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:22633` | `// The `static thread_local std::vector<...> g_mutation_stack`` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:22642` | `static thread_local std::vector<MutationCheckpoint> g_main_thread_stack;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:22643` | `static thread_local std::vector<YieldBoundaryCheckpoint> g_main_thread_yield_checkpoints;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:22649` | `static thread_local void* g_current_fiber_void;` | GC/context state | 线程/fiber 执行上下文状态; 由 safepoint/segment 生命周期管理 |
| `src/compiler/evaluator.ixx:22653` | `static thread_local std::uint64_t tls_fiber_mint_override_;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:22851` | `// Issue #236 follow-up / #1746: per-fiber (thread_local) depth` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:22854` | `// `thread_local std::unordered_map<std::uint64_t, std::unordered_map<std::uint64_t, int>>`` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:24115` | `thread_local std::uint32_t depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator.ixx:24119` | `static thread_local bool read_held = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:24123` | `static thread_local bool write_held = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator.ixx:24127` | `static thread_local std::uint32_t shared_adopt_count = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator.ixx:24131` | `static thread_local std::uint32_t unique_adopt_count = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_ctor.cpp:40` | `static thread_local std::vector<aura::messaging::HeapMutexFn> g_heap_mutex_stack;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_ctor.cpp:546` | `// Fiber TenantScope lifecycle: a resume scope left in thread_local` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_env.cpp:303` | `// (thread_local since lookup can be called from multiple fibers).` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_env.cpp:318` | `// eval_flat C-stack depth). Pure thread_local summed concurrent stackful` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_env.cpp:394` | `static thread_local std::array<TopEnvLookupCacheEntry, kTopEnvLookupCacheSize> cache{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_env.cpp:404` | `thread_local int t_env_bind_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_env.cpp:466` | `// the same check runs after them (below). Fast path: one thread_local` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_env.cpp:2541` | `static thread_local const std::uint64_t token = []() noexcept {` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_env.cpp:2564` | `static thread_local EnvFrameTlab tlab;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_env.cpp:2885` | `static thread_local EnvFrameTlab tlab;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_env.cpp:3122` | `thread_local CallEnvMemo tls_call_env_memo;` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/compiler/evaluator_env.cpp:5136` | `static thread_local int compact_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_env.cpp:6539` | `// private. Fast path: one thread_local load.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:101` | `static thread_local std::uint64_t last_us = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_eval_flat.cpp:596` | `thread_local ApplyDensifySeqTls t{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:712` | `thread_local bool t_apply_densify_refused = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:993` | `thread_local ApplyClosureTlsCache cache{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:1023` | `thread_local ApplyMeter tls_apply_meter;` | owner-keyed meter | Evaluator* + instance_id 校验; 跨 Evaluator 重置 (bind_apply_meter) |
| `src/compiler/evaluator_eval_flat.cpp:1329` | `thread_local TwRootSet* t_tw_cur = nullptr;` | GC root segment pointer | TwRootSet* 当前 fiber/线程段; 段本体注册在 g_tw_registry 并由 STW 快照读取 |
| `src/compiler/evaluator_eval_flat.cpp:1330` | `thread_local std::uint64_t t_tier_gc_alloc_debt = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:1331` | `thread_local TwThreadDefaultSeg t_tw_default;` | GC root segment | TwRootSet 默认线程段; 注册进 g_tw_registry |
| `src/compiler/evaluator_eval_flat.cpp:1332` | `thread_local std::vector<TwRootSet*> t_tw_prev;` | GC root segment | fiber 段栈; 迁出/回收时消费 |
| `src/compiler/evaluator_eval_flat.cpp:1333` | `thread_local bool t_tw_stw_owner = false;` | GC collector state | 仅 STW 收集线程置位; 离开 epoch 复位 |
| `src/compiler/evaluator_eval_flat.cpp:1361` | `thread_local std::uint32_t t_tw_pending_poll = 0;` | GC poll scalar | safepoint 轮询计数; 与 Evaluator 状态无关 |
| `src/compiler/evaluator_eval_flat.cpp:1366` | `thread_local std::uint64_t t_gc_budget_poll_tick = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_eval_flat.cpp:1371` | `thread_local bool t_inject_badalloc_on_reclaim = false;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_eval_flat.cpp:1372` | `thread_local std::uint64_t t_gc_budget_force_sample_us = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:1717` | `thread_local TwMeter tls_tw_meter;` | owner-keyed meter | Evaluator* + owner_instance 校验; flush 校验 expected owner |
| `src/compiler/evaluator_eval_flat.cpp:1792` | `thread_local TwMetaCache tls_tw_meta;` | owner-keyed cache | instance_id + cid + epoch 校验; 顶层 eval 清空 |
| `src/compiler/evaluator_eval_flat.cpp:1878` | `thread_local bool tls_inline_package_arm = false;` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/compiler/evaluator_eval_flat.cpp:1879` | `thread_local std::uint16_t tls_inline_package_id = 0;` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/compiler/evaluator_eval_flat.cpp:2812` | `thread_local bool t_tw_blocked_wait_collect = false;` | GC/context state | 线程/fiber 执行上下文状态; 由 safepoint/segment 生命周期管理 |
| `src/compiler/evaluator_eval_flat.cpp:2816` | `thread_local bool t_tw_blocked_wait_keep_pairs = false;` | GC/context state | 线程/fiber 执行上下文状态; 由 safepoint/segment 生命周期管理 |
| `src/compiler/evaluator_eval_flat.cpp:4780` | `thread_local std::optional<aura::diag::Diagnostic> pending_apply_diagnostic;` | transient park | 每次原语调用前清空, consume 即 reset; 不跨 eval 持有 |
| `src/compiler/evaluator_eval_flat.cpp:4794` | `// Common case is an empty park: one thread_local check, no name compare.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:5569` | `thread_local std::vector<LinearBorrowRecord> tls_linear_borrows;` | scope-keyed state | 记录 flat/generation/cell/env; scope 结束与顶层 eval 清空 |
| `src/compiler/evaluator_eval_flat.cpp:5761` | `static thread_local int t_apply_ws_retry = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_eval_flat.cpp:6661` | `thread_local std::vector<LegacyMacroFrame> t_legacy_macro_frames;` | scope-keyed stack | LegacyMacroFrameGuard RAII push/pop; 仅当前动态作用域 |
| `src/compiler/evaluator_eval_flat.cpp:7149` | `// one thread_local load and the original in-place path runs.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:9076` | `// #2650 / #2649: not pure thread_local either — stackful ucontext` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:9093` | `// thread_local is safe even under stackful fibers: the arm bracket` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:9114` | `thread_local FloatLocalArmStack g_float_local_arm;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:9311` | `thread_local SetCellSite tls_set_cell[16];` | owner-keyed cache | flat_uid + env + top_gen + cells_n 校验 |
| `src/compiler/evaluator_eval_flat.cpp:9312` | `thread_local std::uint32_t tls_set_cell_next = 0;` | owner-keyed cache | flat_uid + env + top_gen + cells_n 校验 |
| `src/compiler/evaluator_eval_flat.cpp:9344` | `thread_local std::array<TopCellSite, kTopCellCacheSize> tls_top_cell_var{};` | owner-keyed cache | flat_uid + sym 索引 + top_gen/flat_gen 校验 |
| `src/compiler/evaluator_eval_flat.cpp:9365` | `thread_local std::array<CallClosureSite, ::aura::scale::kBits64> tls_call_closure{};` | owner-keyed cache | flat_uid + call_id + top_gen/flat_gen 校验; 顶层 eval 清空 |
| `src/compiler/evaluator_eval_flat.cpp:9384` | `thread_local CallEnvPool tls_call_env_pool;` | execution-context pool | 每个 lease 经 reset_for_delegated_call 重设 owner_/pool/arena_frame_id; 释放时 release_call_frame_refs |
| `src/compiler/evaluator_eval_flat.cpp:9410` | `thread_local std::uint32_t tls_hot_arg_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_eval_flat.cpp:9474` | `thread_local std::array<PrimCallSite, kPrimCallCacheSize> tls_prim_call{};` | owner-keyed cache | flat_uid + node + top_gen/flat_gen 校验 |
| `src/compiler/evaluator_eval_flat.cpp:9475` | `thread_local FastISite tls_fast_i[16];` | owner-keyed cache | flat pointer + flat_uid + flat_gen 三重校验 (FastISite) |
| `src/compiler/evaluator_eval_flat.cpp:9476` | `thread_local int tls_fast_i_n = 0;` | owner-keyed cache | flat pointer + flat_uid + flat_gen 三重校验 (FastISite) |
| `src/compiler/evaluator_eval_flat.cpp:9477` | `thread_local const aura::ast::FlatAST* tls_fast_flat = nullptr;` | scoped execution cache | FastFlatScope RAII 保存/恢复 per-eval flat 指针 |
| `src/compiler/evaluator_eval_flat.cpp:9480` | `// OS threads mid-eval_flat_body, so never read/write thread_local tls_fast_flat` | scoped execution cache | FastFlatScope RAII 保存/恢复 per-eval flat 指针 |
| `src/compiler/evaluator_eval_flat.cpp:9502` | `thread_local std::uint8_t tls_fast_keep[16] = {};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:9527` | `thread_local bool tls_structural_miss = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:10972` | `thread_local AccelLatch tls_accel_latch;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:11785` | `// pre-overlay cell. One thread_local load (the fiber test above is the` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:13711` | `// in the overlay's private cell (one thread_local load` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_eval_flat.cpp:14331` | `thread_local ContextLocal<ModuleCaptureShare> share_cache;` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/compiler/evaluator_eval_flat.cpp:14563` | `static thread_local VarResSite tls_var_res[128];` | owner-keyed cache | name_res_uid + node + sym 索引, 记录 flat_gen/uid |
| `src/compiler/evaluator_eval_flat.cpp:15633` | `static thread_local int t_ws_inline_retry = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_eval_flat.cpp:17366` | `thread_local HygMemoTls tls_hyg_memo;` | owner-keyed cache | flat_uid + flat pointer + site/epoch/body_id/expand 校验 |
| `src/compiler/evaluator_eval_flat.cpp:18651` | `// Issue #991: thread_local counters (shared Evaluator, multi-worker).` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_eval_flat.cpp:18652` | `thread_local std::size_t t_last_auto_gc_eval_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_eval_flat.cpp:18653` | `thread_local std::string t_last_warn_level;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_eval_flat.cpp:18866` | `static thread_local std::uint32_t eval_visit_poll_tick = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_fiber_mutation.cpp:278` | `// definition is here so the thread_local variable is in` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:279` | `// exactly one TU. Each fiber has its own stack (thread_local` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:281` | `// they share the thread's thread_local; the stack is` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:287` | `// `g_main_thread_stack` is a thread_local fallback for` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:291` | `thread_local std::vector<aura::compiler::Evaluator::MutationCheckpoint>` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:293` | `thread_local std::vector<aura::compiler::Evaluator::YieldBoundaryCheckpoint>` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:295` | `thread_local void* aura::compiler::Evaluator::g_current_fiber_void;` | GC/context state | 线程/fiber 执行上下文状态; 由 safepoint/segment 生命周期管理 |
| `src/compiler/evaluator_fiber_mutation.cpp:297` | `thread_local std::uint64_t aura::compiler::Evaluator::tls_fiber_mint_override_ = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:392` | `// previous thread_local Evaluator* pointer). When fiber:spawn` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:410` | `thread_local aura::compiler::Evaluator* g_query_evaluator = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:412` | `// that run on worker threads (g_query_evaluator is thread_local).` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:436` | `static thread_local const std::uint64_t token = [] {` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:676` | `thread_local std::vector<aura::ast::FlatAST::StableNodeRef> out;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:1377` | `// of a single thread_local pointer.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:1395` | `// of a single thread_local pointer.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:1440` | `// depth slot for MutationBoundaryGuard. thread_local nested map keyed by` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:1456` | `thread_local int null_slot = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_fiber_mutation.cpp:1462` | `// thread_local unique_ptr auto-deletes the Slot on thread exit;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:1466` | `thread_local std::unique_ptr<Slot> slot = std::make_unique<Slot>();` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_fiber_mutation.cpp:1479` | `thread_local int g_eval_current_shared_pin_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_fiber_mutation.cpp:1496` | `thread_local std::uint64_t g_parallel_task_region_key = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:1497` | `thread_local std::uint64_t g_parallel_task_cone_mask = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:1560` | `// Issue #1133: thread_local may be null on worker threads spawned` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:1811` | `// worker thread's g_query_evaluator (thread_local) and` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:2775` | `thread_local QuiescentResumeCache tls_qcache{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:3333` | `thread_local std::uint64_t tls_spawn_body_cid = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:3598` | `thread_local std::optional<aura::core::TransactionGuard> g_orch_agent_body_tx{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:3610` | `thread_local OrchSoftTxState g_orch_soft_tx_state{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:3612` | `thread_local std::uint8_t g_orch_body_acq_deny = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:3614` | `thread_local int g_orch_soft_boundary_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_fiber_mutation.cpp:3619` | `thread_local Evaluator* g_orch_soft_boundary_ev = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:3944` | `// module is linked. Holds the RAII scope in a thread_local so the` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:3948` | `thread_local std::unique_ptr<Evaluator::TenantScope> g_fiber_tenant_scope{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:3952` | `thread_local std::uint64_t g_fiber_prev_quota_tenant{0};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_fiber_mutation.cpp:3953` | `thread_local bool g_fiber_quota_tenant_bound{false};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_gc.cpp:159` | `thread_local std::uint64_t t_gc_sweep_closure_hi = 0;` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/compiler/evaluator_gc.cpp:2695` | `thread_local PairTlabTls tls_pair_tlab{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_mutation_boundary.cpp:147` | `static thread_local aura::compiler::Evaluator::MutationBoundaryGuard* g_tls_outermost_guard =` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_mutation_boundary.cpp:184` | `static thread_local bool g_tls_mutation_audit_wal_precommitted = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_mutation_boundary.cpp:188` | `static thread_local std::size_t g_tls_nested_hot_cone_from = ~std::size_t{0};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_mutation_boundary.cpp:286` | `static thread_local bool (*g_tls_test_recover_fn)(void* ctx) noexcept = nullptr;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_mutation_boundary.cpp:287` | `static thread_local void* g_tls_test_recover_ctx = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_mutation_boundary.cpp:1607` | `static thread_local bool t_heap_auto_guard_admit = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_mutation_boundary.cpp:3781` | `thread_local std::uint64_t id = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_mutation_boundary.cpp:3790` | `thread_local int g_region_published_shard = -1;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_mutation_boundary.cpp:3791` | `thread_local bool g_region_occ_adopted = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_mutation_boundary.cpp:4307` | `// The depth is shared (static thread_local) so` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_mutation_boundary.cpp:4335` | `// Issue #236 / #1746 / #3552: thread_local depth counter keyed by` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_mutation_boundary.cpp:8988` | `thread_local std::uint64_t g_tg_region_key = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_primitives_agent.cpp:238` | `// therefore flaked ~30% of runs. The thread_local engine still satisfies` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_primitives_agent.cpp:241` | `thread_local std::mt19937 rng{5489u};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_primitives_agent.cpp:5315` | `// thread_local handle for concurrent-enter. None of those` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_primitives_bytes.cpp:269` | `static thread_local std::array<BytesFastResolveEntry, ::aura::scale::kBits32> fast_cache{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_primitives_fiber_cow.cpp:86` | `// env read path loads this thread_local once and touches the registry` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_primitives_fiber_cow.cpp:254` | `thread_local std::uint32_t t_fiber_cow_overlay_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_primitives_messaging.cpp:144` | `thread_local std::int64_t s_tls_fiber_body_id = 0;` | GC/context state | 线程/fiber 执行上下文状态; 由 safepoint/segment 生命周期管理 |
| `src/compiler/evaluator_primitives_messaging.cpp:466` | `// relock around the wait. A bare thread_local either lost the pointer` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_primitives_messaging.cpp:575` | `thread_local bool s_tls_in_fiber_body = false;` | GC/context state | 线程/fiber 执行上下文状态; 由 safepoint/segment 生命周期管理 |
| `src/compiler/evaluator_primitives_messaging.cpp:581` | `thread_local bool s_tls_cli_body_solo = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_primitives_messaging.cpp:728` | `// fibers on ONE OS thread, so they share this thread_local. The old` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_primitives_messaging.cpp:1238` | `// is thread_local and a park may resume the fiber on another worker.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_primitives_messaging.cpp:3039` | `// fiber's stack frame, not in thread_local state.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_primitives_messaging.cpp:3042` | `// thread_local state belongs to the worker, so the` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_primitives_messaging.cpp:3076` | `// before any yield. Re-reading thread_local g_current_fiber` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_primitives_mutate.cpp:168` | `thread_local int g_evo_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_primitives_mutate.cpp:996` | `static thread_local bool pending = false;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_primitives_obs_jit.cpp:2564` | `static thread_local std::vector<std::int64_t> values;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_primitives_obs_jit.cpp:2585` | `static thread_local std::vector<FlatHashTable*> owned;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_primitives_obs_jit.cpp:2586` | `static thread_local std::array<std::vector<std::int64_t>, 8> group_values;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_security.cpp:50` | `static thread_local char g_package_deny[384]{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_security.cpp:1047` | `static thread_local bool redirecting = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/evaluator_typecheck.cpp:102` | `static thread_local int depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/evaluator_typecheck.cpp:2550` | `thread_local bool g_commit_cs_truncated_inject_pending = false;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/ext_host_frame.hh:9` | `// inside a fiber, or in a thread_local fallback outside a fiber.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ffi_hot_path.hh:37` | `inline thread_local std::uint64_t t_render_effect_token = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ffi_hot_path.hh:38` | `inline thread_local std::uint64_t t_render_effect_fiber = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ffi_hot_path.hh:42` | `inline thread_local std::uint64_t t_render_effect_tenant = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ffi_hot_path.hh:43` | `inline thread_local std::uint64_t t_render_effect_fiber_override = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ffi_hot_path.hh:44` | `inline thread_local bool t_render_effect_fiber_override_set = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ffi_primitives_impl.cpp:160` | `thread_local void* t_ext_host_head = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ffi_primitives_impl.cpp:164` | `thread_local const void* t_ext_lookup_owner = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ffi_primitives_impl.cpp:165` | `thread_local std::uint64_t t_ext_lookup_gen = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ffi_primitives_impl.cpp:166` | `thread_local ExtHostBinding t_ext_lookup_binding{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ffi_primitives_impl.cpp:171` | `thread_local ExtHostBinding t_ext_implicit_binding{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ffi_primitives_impl.cpp:172` | `thread_local std::uint64_t t_ext_implicit_gen = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ffi_primitives_impl.cpp:173` | `thread_local bool t_ext_implicit_valid = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ffi_primitives_impl.cpp:380` | `thread_local ExtOffloadCall* g_ext_call = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ffi_primitives_impl.cpp:382` | `thread_local bool g_ext_no_host = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ffi_primitives_impl.cpp:618` | `thread_local ExtCallRoots* t_ext_roots = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/fiber_bridge.cpp:388` | `// Without the stackmap TU, fibers keep the worker thread_local FrameStack.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/frame_budget.hh:93` | `inline thread_local int t_budget_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/frame_budget.hh:94` | `inline thread_local std::uint64_t t_enter_ns = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/frame_budget.hh:95` | `inline thread_local std::uint64_t t_deadline_ns = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/frame_budget.hh:172` | `inline thread_local bool t_present_degrade = false;` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/compiler/gc_coord_scope.h:189` | `thread_local Scope* cur = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/gc_roots.hh:439` | `thread_local ThreadRootList* t_bound = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/gc_roots.hh:450` | `// than in a worker thread_local. A RootSpan/Rooted created inside a` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/gc_roots.hh:478` | `thread_local ThreadLocalListGuard guard;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/hot_update_registry.cpp:66` | `thread_local int g_soft_reemit_boundary_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/hotness.cpp:50` | `static thread_local TlsCache cache;` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/compiler/hotness.cpp:453` | `static thread_local LifecycleTlsCache cache;` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/compiler/ir_cache_boundary_restamp.hh:20` | `thread_local std::vector<std::string> names;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ir_cache_boundary_restamp.hh:39` | `thread_local std::vector<IrCacheBoundaryRestampHook> stack;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ir_executor.ixx:253` | `// thread_local, which stranded the deopt-resume target when the frame` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ir_executor_impl.cpp:547` | `// context; the thread_local is only the cached context pointer.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ir_inflight_roots.hh:51` | `inline thread_local std::vector<Provider> g_providers;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ir_soa.ixx:1025` | `thread_local IRFunctionSoA* fn = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ir_soa.ixx:1029` | `thread_local std::uint32_t streak = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/jit_disk_cache.cpp:50` | `thread_local std::uint32_t t_disk_cache_mu_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/jit_typed_mutation_stats.h:66` | `inline thread_local int g_dirty_pipeline_tls_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/jit_typed_mutation_stats.h:67` | `inline thread_local std::uint64_t g_tls_dirty_pipeline_skips = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/jit_typed_mutation_stats.h:68` | `inline thread_local std::uint64_t g_tls_dirty_pipeline_runs = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/lock_order_audit.h:426` | `inline thread_local std::uint32_t g_depth[static_cast<std::uint8_t>(Level::kCount)] = {};` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/locked_string_heap.hh:848` | `static thread_local std::array<TlsEntry, 4> tls{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/lowering_impl.cpp:49` | `static thread_local LowerSoAEmitSnapshot g_last_soa_snapshot;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/lowering_impl.cpp:51` | `static thread_local LoweringObservabilityHooks g_lowering_hooks{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/lowering_impl.cpp:2709` | `// Issue #896 Phase 2: generation-stamped thread_local cache so` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/lowering_impl.cpp:2741` | `static thread_local Cache cache;` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/compiler/lowering_impl.cpp:2858` | `static thread_local RegionPassDone region_done;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/macro_expansion.cpp:2821` | `thread_local bool v = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/macro_expansion.cpp:2972` | `static thread_local bool s_warned_this_call = false;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/mark_all_owner_clear.hh:11` | `thread_local bool flag = false;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/messaging_bridge_impl.cpp:48` | `thread_local bool t_offload_private_eval = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/messaging_bridge_impl.cpp:51` | `thread_local bool t_stats_registration_suppressed = false;` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/compiler/mutate_dispatch.hh:105` | `inline thread_local std::uint64_t g_mutate_guard_acquire_gen{0};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/mutate_type_gate.hh:110` | `static thread_local ThreadOverride state;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/mutation_concurrency_health.hh:245` | `inline thread_local MutationConcurrencyHealthSnapshot g_health_admit_override_storage{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/mutation_concurrency_health.hh:246` | `inline thread_local bool g_health_admit_override_armed = false;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/mutation_hold_budget.h:211` | `thread_local std::uint64_t key = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/mutation_hold_budget.h:231` | `thread_local std::uint64_t host = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/mutation_hold_budget.h:268` | `thread_local const char* slot = nullptr;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/mutation_hold_budget.h:417` | `// Cross-fiber cancel note: g_current_fiber is thread_local; the` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ownership_escape_lowering_gate.h:147` | `extern thread_local EscapeGateKey current_escape_key;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/ownership_rebind.cpp:196` | `thread_local std::vector<OwnershipRebindNodeId> scratch;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/pass_pipeline_core.ixx:380` | `inline thread_local int g_pipeline_hotpath_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/pass_pipeline_core.ixx:381` | `inline thread_local std::uint64_t g_pipeline_mutation_epoch = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/root_remap_pass.ixx:98` | `// Not thread_local: module import into non-PIC issue-test executables +` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/runtime_ssot.cpp:174` | `thread_local TlsPairBump tls_pair_bump{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/runtime_ssot.cpp:190` | `thread_local TlsPairIds tls_pair_ids{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/runtime_ssot.cpp:352` | `thread_local int t_fiber_body_depth = 0;` | GC/context state | 线程/fiber 执行上下文状态; 由 safepoint/segment 生命周期管理 |
| `src/compiler/runtime_ssot.cpp:354` | `thread_local int t_fiber_body_parked = 0;` | GC/context state | 线程/fiber 执行上下文状态; 由 safepoint/segment 生命周期管理 |
| `src/compiler/runtime_ssot.cpp:355` | `thread_local bool t_sweep_gate_owner = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/runtime_ssot.cpp:366` | `thread_local bool t_fiber_body_walk_certified = false;` | GC/context state | 线程/fiber 执行上下文状态; 由 safepoint/segment 生命周期管理 |
| `src/compiler/runtime_ssot.cpp:367` | `thread_local bool t_fiber_body_uncertified = false;` | GC/context state | 线程/fiber 执行上下文状态; 由 safepoint/segment 生命周期管理 |
| `src/compiler/runtime_ssot.cpp:492` | `thread_local const std::size_t idx =` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/runtime_ssot.cpp:838` | `thread_local JitPairClaim tls_jit_pair_ids;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/runtime_ssot.cpp:952` | `thread_local PairRootCtx t_pair_roots_thread;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/runtime_ssot.cpp:953` | `thread_local PairRootCtx* t_pair_roots_cur = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/runtime_ssot.cpp:1005` | `thread_local ThreadRootGuard t_pair_roots_guard;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/runtime_ssot.cpp:1356` | `static thread_local AuraJitHostPinShard* tl_jit_host_pin_shard = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/runtime_ssot.cpp:2342` | `thread_local std::int64_t t_hash_mutate_stack[8];` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/runtime_ssot.cpp:2343` | `thread_local int t_hash_mutate_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/runtime_ssot.cpp:2372` | `thread_local std::array<std::uint8_t, 8> t_vector_mutate_stack{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/runtime_ssot.cpp:2373` | `thread_local int t_vector_mutate_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/security_capabilities.h:205` | `static thread_local int depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/service.ixx:229` | `static thread_local EvalMutexWaitTls t_eval_mutex_wait_tls;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/service.ixx:551` | `// linear / lock / top-cell wires with &evaluator_. A thread_local stack` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/service.ixx:555` | `inline thread_local std::vector<aura::compiler::Evaluator*> g_linear_hook_eval_stack;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/service.ixx:556` | `static thread_local std::vector<aura::compiler::Evaluator*> g_lock_hook_eval_stack;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/service.ixx:701` | `static thread_local std::string tls_sym_name;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/service.ixx:749` | `static thread_local JitToEvalCache6009 state;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/service.ixx:2325` | `// Issue #984: clear thread_local lowering hooks on reset so a` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/service.ixx:6997` | `thread_local const bool reset_suppressed = [] {` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/compiler/service.ixx:7002` | `thread_local std::unique_ptr<aura::jit::AuraJIT> jit;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/service.ixx:7003` | `thread_local std::unordered_map<std::string, CachedCode_> code_cache;` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/compiler/service.ixx:7602` | `// never a half-written one. One thread_local load when no overlay is` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/service.ixx:8323` | `static thread_local TwTierState4682 state;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/service.ixx:8931` | `static thread_local std::array<TwFast4682, ::aura::scale::kBits64> tw_fast;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/service.ixx:8995` | `static thread_local std::unordered_map<std::uint64_t, std::string> tw_canon;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/service.ixx:9314` | `static thread_local int conv_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/service.ixx:9871` | `static thread_local std::array<ActiveNativeEntry4682, ::aura::scale::kBits64>` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/service.ixx:9873` | `static thread_local std::uint32_t active_native_n = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/service.ixx:10262` | `static inline thread_local std::uint32_t retired_resolve_depth_ = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/service.ixx:16191` | `// install sets thread_local hooks; clear must be called on session` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/service_ctor.cpp:423` | `thread_local char buf[1536];` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/service_dirty.cpp:284` | `static thread_local int t_flushing = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/service_exec_jit.cpp:211` | `thread_local JitDeoptHostState t_jit_deopt_host;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/service_exec_jit.cpp:285` | `thread_local int t_jit_osr_busy = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/shape_profiler.cpp:347` | `thread_local TlsMergeState g_shape_tls_merge;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/spec_jit_controller.cpp:17` | `thread_local void* g_tls_storm_eval_context = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/stackmap.cpp:98` | `thread_local FrameStack* t_active_frame_stack = nullptr;` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/compiler/stackmap.cpp:558` | `thread_local FrameStack stack;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/stackmap.cpp:559` | `thread_local const ThreadStackRegistrar registrar(&stack);` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/subset_c.ixx:482` | `"thread_local", "true", "typeof", "typeof_unqual",` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/tier1_stencil.cpp:46` | `thread_local bool t_fallback = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/tier1_stencil.cpp:47` | `thread_local const std::atomic<int>* t_tier_state = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/type_checker_impl.cpp:776` | `thread_local std::vector<std::uint32_t> g_adt_reverify_pending_tls;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/type_checker_impl.cpp:6216` | `thread_local const void* seeded_pass_engine = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/type_feedback.h:262` | `static thread_local Tls tls;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:114` | `inline thread_local void* g_tls_audit_commit_readiness_evaluator = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:966` | `inline thread_local std::vector<CompositeRequiredTypeId> g_composite_required_solved_pending{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:1182` | `inline thread_local bool g_tls_mid_fallback_refuse_se_emitted = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:1860` | `inline thread_local std::int32_t g_linear_ir_fastpath_boundary_depth_override{-1};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:2343` | `inline thread_local bool g_tls_outermost_persist_reject_needs_restore = false;` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/compiler/typed_mutation_audit.h:2379` | `inline thread_local bool g_tls_outermost_audit_rollback_needs_fail = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:2517` | `inline thread_local std::uint8_t g_tls_remount_latched_green_veto{0};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:3271` | `inline thread_local std::uint64_t g_tls_boundary_audit_mid = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:3272` | `inline thread_local bool g_tls_boundary_audit_noted = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:3274` | `inline thread_local std::uint64_t g_tls_boundary_audit_tenant = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:3292` | `inline thread_local std::uint32_t g_tls_boundary_target_node = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:3690` | `inline thread_local void* g_tls_stamp_last_look_tc = nullptr;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/typed_mutation_audit.h:3691` | `inline thread_local bool g_tls_stamp_last_look_rejected = false;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/typed_mutation_audit.h:3850` | `inline thread_local std::uint8_t g_tls_deferred_outermost_green_would_allow{0};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:3851` | `inline thread_local std::uint8_t g_tls_deferred_outermost_green_linear_ok{0};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:3862` | `inline thread_local std::uint64_t g_tls_deferred_outermost_green_invalidate_gen{0};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:3863` | `inline thread_local std::uint64_t g_tls_deferred_outermost_green_live_goals{0};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:3864` | `inline thread_local std::uint64_t g_tls_deferred_outermost_green_fp{0};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:3865` | `inline thread_local std::uint64_t g_tls_deferred_outermost_green_linear_roots{0};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:3866` | `inline thread_local std::uint64_t g_tls_deferred_outermost_green_mid{0};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:5040` | `inline thread_local std::uint64_t g_tls_composite_batch_join_mid = 0;` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/compiler/typed_mutation_audit.h:5144` | `inline thread_local std::uint64_t g_tls_enforcement_link_mid = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:5145` | `inline thread_local EnforcementLinkKind g_tls_enforcement_link = EnforcementLinkKind::None;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:5207` | `inline thread_local std::uint64_t g_tls_reemit_captured_session_mid = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:5260` | `inline thread_local std::uint64_t g_tls_invariant_deny_se_mid = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:5274` | `inline thread_local const char* g_tls_boundary_deny_op = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/typed_mutation_audit.h:5295` | `inline thread_local const char* g_tls_last_boundary_deny_op = nullptr;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/typed_mutation_audit_hooks.cpp:102` | `thread_local EscapeGateKey current_escape_key{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/user_arity.hh:9` | `// thread_local so the tree-walker TU and the IR interpreter TU share it.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/user_arity.hh:22` | `inline thread_local std::string pending_user_arity_message;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/compiler/value_tags.h:583` | `thread_local EvalValueTag prev = EvalValueTag::Unknown;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/value_tags.h:584` | `thread_local std::uint32_t run = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/compiler/worker_tlab_context.hh:128` | `static thread_local Holder holder;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/arena.ixx:356` | `thread_local const std::uint64_t tag = next.fetch_add(1, std::memory_order_relaxed);` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/arena.ixx:5573` | `// Issue #3633: drain the pass's covered-old probe (thread_local,` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/arena_auto_policy_stats.h:58` | `inline thread_local int g_render_hotpath_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/core/ast.ixx:6592` | `// (or children_safe) over raw children() / thread_local` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/ast.ixx:12952` | `// Also pins the underlying PCV storage in a thread_local SafePCVSpan` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/ast.ixx:12963` | `thread_local SafePCVSpan<NodeId> pin_keep;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/ast.ixx:12965` | `thread_local std::vector<StableNodeRef> buf;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/boot_timing.hh:110` | `static thread_local std::vector<ModuleFrame> stack;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/cpp26_contract_stats.h:300` | `static thread_local std::uint32_t n = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/escape_analysis.hh:400` | `thread_local std::uint32_t sample_tick = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/core/escape_analysis.hh:636` | `inline thread_local std::uint64_t tls_current_site_key = 0;` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/core/escape_analysis.hh:637` | `inline thread_local const char* tls_current_site_label = "";` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/core/fiber_context.cpp:4` | `// The pointer the running thread caches is the ONLY thread_local here; the` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/fiber_context.cpp:16` | `thread_local Context* t_ctx_cur = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/fiber_context.cpp:17` | `thread_local Context* t_ctx_plain_view = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/fiber_context.cpp:22` | `// early. A raw thread_local pointer is NOT destroyed at thread exit, so` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/fiber_context.cpp:27` | `thread_local gsl::owner<Context*> t_ctx_plain = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/fiber_context.cpp:31` | `thread_local std::vector<Context*> t_ctx_prev;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/fiber_context.cpp:44` | `thread_local int t_ctx_slot = -1;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/core/fiber_context.cpp:77` | `thread_local PlainContextOwner t_ctx_plain_owner;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/fiber_context.cpp:86` | `// thread (a thread_local with a non-trivial destructor is only` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/fiber_context.hh:10` | `// thread_local strands (or corrupts) the value.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/fiber_context.hh:13` | `// created at spawn, and a thread_local CACHED POINTER to the segment the` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/fiber_context.hh:17` | `// threads keep exact thread_local semantics.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/fiber_context.hh:19` | `// Only the pointer is thread_local; the values never move between threads,` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/fiber_context.hh:97` | `// The field comments name the thread_local each one replaced.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/fiber_context.hh:199` | `// Issue #6197: fiber-local park/reclaim state (was thread_local).` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/fiber_context.hh:201` | `// Issue #6197: named-let stack-pointer accelerators (was thread_local).` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/fiber_context.hh:254` | `// thread_local) so it follows a scheduler fiber across a steal.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/fiber_context.hh:327` | `// thread_local would be duplicated per module TU under GCC module linkage,` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/fiber_context.hh:329` | `extern thread_local Context* t_ctx_cur;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/fiber_context.hh:334` | `extern thread_local Context* t_ctx_plain_view;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/gc_hooks.h:263` | `inline thread_local bool t_gc_safepoint_owner = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/gc_hooks.h:1737` | `// resume on another worker; a bare thread_local then either loses the` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/gc_pause_trace.hh:151` | `thread_local CycleContext ctx{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/moving_cover_probe.h:5` | `// rewrites (densify-key hit) into a thread_local scratch vector; the` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/moving_cover_probe.h:12` | `// thread_local + last-call semantics (#2376 pattern): cleared at pass` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/moving_cover_probe.h:25` | `inline thread_local std::vector<void*> t_covered_old;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/panic_checkpoint_raii.ixx:83` | `// needing a thread_local "current evaluator" pointer.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/perf_obs.hh:12` | `//     thread_local destructors at process exit.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/perf_obs.hh:443` | `thread_local TlsAllocSlot slot;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/core/perf_obs.hh:531` | `thread_local AllocSiteTrampolineGuard* head = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/perf_obs.hh:711` | `static thread_local FiberBlockCache cache;` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/core/persistent_child_vector.hh:248` | `// fiber's context instead of a thread_local.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/persistent_child_vector.hh:766` | `thread_local TlsFreelist fl;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/persistent_child_vector.hh:772` | `thread_local char tls_token{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/persistent_child_vector.hh:902` | `// use thread_local last-hit flag set in make_from_tls_or_new).` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/persistent_child_vector.hh:904` | `thread_local bool hit = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/provenance_tracker.hh:543` | `inline thread_local int s_linear_enforce_boundary_strict_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/core/region_heap.hh:400` | `inline thread_local volatile bool region_tls_holder_dead = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/region_heap.hh:403` | `static thread_local RegionTlsHolder holder;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/request_arena.hh:528` | `thread_local RequestArenaStack s;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/request_arena.hh:533` | `thread_local RequestArenaStack* ptr = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/runtime_config.hh:179` | `thread_local std::shared_ptr<const Snapshot> held;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/runtime_config.hh:180` | `thread_local std::uint64_t held_generation = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/security_event_wal.hh:1107` | `static thread_local std::uint64_t n = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/sharded_counter.h:87` | `static thread_local std::size_t idx = claim_shard();` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/core/zero_copy_output.hh:175` | `// Process-local default frame arena for present_batch (thread_local for fiber safety).` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/core/zero_copy_output.hh:177` | `static thread_local FrameBumpArena arena;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/orch/agent_scope.h:498` | `// Issue #3366: HardDeny thread_local handle. NOT pushed to` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/parser/parser_impl.cpp:568` | `thread_local int t_qq_level = 0;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/fiber.cpp:232` | `thread_local Fiber* g_current_fiber = nullptr;` | GC/context state | 线程/fiber 执行上下文状态; 由 safepoint/segment 生命周期管理 |
| `src/serve/fiber.cpp:265` | `thread_local WorkerContext* g_worker_ctx = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/fiber.cpp:754` | `thread_local std::size_t g_host_eval_c_stack_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/serve/fiber.cpp:755` | `thread_local std::size_t g_host_env_lookup_depth = 0;` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/serve/fiber.cpp:1469` | `thread_local FiberStackTlsSlot t_fiber_stack_tls{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/fiber.cpp:2263` | `// thread_local current_fiber pointer so the` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/fiber.cpp:2347` | `// Without this, M:N yield/migrate leaves the worker thread_local FrameStack` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/fiber.cpp:2450` | `// swapcontext does not reliably round-trip thread_local under` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/fiber.cpp:3267` | `// Re-reading the thread_local g_current_fiber after a BlockingIO` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/fiber.h:163` | `// during work-steal (thief thread must not read thread_local).` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/fiber.h:413` | `// The worker saves its own loop context via thread_local.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/fiber.h:418` | `// Static — uses thread_local g_worker_ctx.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/fiber.h:1470` | `// thread_local, so a fiber that migrates between threads` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/fiber.h:1503` | `// Stackful ucontext fibers share one OS thread; a thread_local depth` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/fiber.h:2089` | `// Fiber::resume() to update the Evaluator's thread_local` | cache/memo | 调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空 |
| `src/serve/fiber.h:2180` | `extern thread_local WorkerContext* g_worker_ctx;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/fiber.h:2186` | `extern thread_local Fiber* g_current_fiber;` | GC/context state | 线程/fiber 执行上下文状态; 由 safepoint/segment 生命周期管理 |
| `src/serve/fiber.h:2199` | `// thread_local (non-fiber CompilerService / test paths).` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/multi_fiber_mailbox.h:302` | `// residual) is a thread_local load — no extra atomics (AC3).` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/multi_fiber_mailbox.h:504` | `inline thread_local std::string_view g_mf_mailbox_starve_note_scope{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/multi_fiber_mailbox.h:1304` | `inline thread_local std::uint64_t g_recv_boundary_reject_window{0};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/multi_fiber_mailbox.h:1412` | `// Happy path: inject==None and no target fiber → thread_local only.` | scalar/transient | 线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权 |
| `src/serve/multi_fiber_mailbox.h:1425` | `// AC3: happy path — no inject, no target. Single thread_local load.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/multi_fiber_mailbox.h:1508` | `inline thread_local std::string_view g_mf_mailbox_bp_note_scope{};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/multi_fiber_mailbox.h:1511` | `inline thread_local std::uint64_t g_mf_mailbox_bp_note_sender{0};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/multi_fiber_mailbox.h:1515` | `inline thread_local bool g_mf_mailbox_bp_suppress_process_bucket{false};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/multi_fiber_mailbox.h:1518` | `inline thread_local bool g_mf_mailbox_bp_self_noted{false};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/multi_fiber_mailbox.h:1876` | `// inject, no target) is thread_local only.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/serve_async.cpp:894` | `// GC hooks for this scheduler. The record_alloc thread_local is set only on` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/serve_async.cpp:896` | `// thread_local in run_serve_async: other threads still see a null collector.` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/serve_async.cpp:948` | `// this specific scheduler. We use a thread_local indirection:` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/serve_async.cpp:949` | `// set a thread_local gc_collector_ptr, then have the hook` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/serve_async.cpp:952` | `thread_local aura::serve::GCCollector* tls_gc_collector = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/steal_safety.h:440` | `inline thread_local MailboxDeliveryInject g_mailbox_delivery_inject{MailboxDeliveryInject::None};` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/steal_safety.h:471` | `inline thread_local void (*g_steal_safety_between_clear_and_hard_and_hook)() noexcept = nullptr;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/worker.cpp:28` | `thread_local bool t_worker_alt_stack = false;` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/worker.cpp:29` | `thread_local std::array<char, ::aura::scale::kBits64* ::aura::scale::kOneK>` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/worker.cpp:986` | `// Issue #970: thread_local RNG — std::rand() is not` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
| `src/serve/worker.cpp:988` | `thread_local std::mt19937 rng{std::random_device{}() ^` | thread-local state | 线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象 |
