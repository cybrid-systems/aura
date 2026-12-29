# RFC: v0.3.17 具身常识层标准库（Embodied Common-Sense Stdlib）

状态：已实现（#6216–#6225）  
范围：`lib/std/` 六个纯 Aura 标准库模块、类型签名、试点与实时性门禁  
基线：Aura v0.3.16（`std/evo-lifecycle` 已落地）

## 1. 定位与目标

为机器人与具身智能提供**确定性、低延迟、可演化**的 System 2 常识层：LLM / VLA
（System 1）负责开放世界感知与泛化，Aura 原子化承载：

- 带时间戳/置信度/TTL 的世界事实与轻量场景图；
- 运行时前向链符号推导、冲突检测与可解释链；
- 单调时钟注入的时序守卫、防抖、看门狗与有界历史 STL 谓词；
- SE(3) / 四元数 / tf-tree / AABB-Sphere-Capsule 物理安全包络；
- 行为树、作用域黑板与 Fiber 非阻塞 tick；
- PDDL 风格动作契约、VLA/LLM 安全拦截网关与 `std/evo-lifecycle` 演化闭环。

所有模块保持**值语义**与确定性可重放：不新增内核公开原语，不依赖网络、真机或
第三方库，所有时间来源可注入虚拟时钟。

## 2. 业界生态对标

| 能力 | 业界参照 | Aura v0.3.17 对应 |
|---|---|---|
| 任务编排与黑板 | BehaviorTree.CPP、py_trees、ROS 2 Nav2 | `std/behavior-tree`：标准组合节点、装饰器、作用域黑板、Fiber tick、JSON/Mermaid 导出 |
| 世界状态与符号规划 | Hydra / ConceptGraphs 3D Scene Graph、PDDL / PDDLStream | `std/world-state` 三元组事实+场景图；`std/reasoner` 前向链规则/不变量/解释链 |
| 时空安全与物理护栏 | ROS 2 `tf2`、Safety Monitor、STL 看门狗 | `std/spatial` SE(3)/tf-tree/碰撞包络；`std/temporal-guard` freshness/dwell/watchdog/STL |
| 双系统演化闭环 | Code-as-Policies、SayCan、Voyager 技能库 | `std/action-contract` + `std/evo-lifecycle` + `std/hot-update`/`mutate:rebind` |

对标只借鉴数据模型与语义分层，不引入其运行时依赖。

## 3. SlimSurface 与边界约束

- **零新增内核原语**：六个模块全部纯 Aura 实现于 `lib/std/`，配套 `.aura-type`；
  `src/` 未增加公开 `primitives.add`，SlimSurface 冻结计数保持不变。
- **职责隔离**：
  - `std/reasoner` 面向 `std/world-state` 的**运行时世界事实**做前向链推导；
  - `std/rule` 保持**代码 AST 规范改写**（pattern + mutate）职责，两者不共享规则存储；
  - `std/mutate` 仍是唯一写路径，`std/contract` / `std/gate` 是唯一安全/验收门禁。
- **生态解耦**：ROS 2 / DDS / Zenoh / CAN / MuJoCo / Isaac Sim / URDF 等中间件与
  仿真器桥接**不进入 `lib/std/`**，后续作为独立包基于 `std/ffi` 提供。
- **标准库外部零依赖**：不 vendor 第三方库；仅依赖标准库模块（`std/hash`、
  `std/list`、`std/string`、`std/math`、`std/vector-math`、`std/spatial`、
  `std/world-state`、`std/reasoner`、`std/temporal-guard`、`std/evo-lifecycle`、
  `std/hot-update` 等）。

## 4. 模块依赖图

```mermaid
graph TD
  hash[std/hash] --> world[std/world-state]
  hash --> reasoner[std/reasoner]
  world --> reasoner
  hash --> tg[std/temporal-guard]
  list --> tg
  vec[std/vector-math] --> spatial[std/spatial]
  math[std/math] --> spatial
  hash --> spatial
  list --> spatial
  hash --> bt[std/behavior-tree]
  list --> bt
  string --> bt
  world --> bt
  world --> ac[std/action-contract]
  reasoner --> ac
  tg --> ac
  spatial --> ac
  evo[std/evo-lifecycle] --> ac
  hot[std/hot-update] --> ac
  spatial --> pilot[examples/embodied-commonsense/pilot.aura]
  bt --> pilot
  ac --> pilot
```

依赖方向保持无环；`std/world-state`、`std/temporal-guard`、`std/spatial` 是低层
纯值模块；`std/reasoner` 只依赖 `world-state`；`std/action-contract` 是唯一
组合层，负责把世界/推导/时序/空间守卫与演化生命周期接线。

## 5. 核心数据结构与命名约定

| 模块 | 前缀 | 核心值 | 关键字段 |
|---|---|---|---|
| `std/world-state` | `ws:` | world-state hash | `facts`、`by-entity`、`by-pred`、`delta`、`subscribers`、`notifications`；事实含 `entity`/`predicate`/`value`/`ts`/`ttl`/`confidence`/`source`/`derived` |
| `std/reasoner` | `reasoner:` | reasoner hash | `rules`、`invariants`、`explanations`、`last-conflicts`、`rules-epoch`/`derived-epoch`；规则含 `when`/`then`/`guard`/`priority`/`confidence`/`ttl` |
| `std/temporal-guard` | `tg:` | clock / history / watchdog hash | `now`；`entries`（`t`/`v`）；看门狗 `last-heartbeat`/`timeout-ms`/`task-deadline`/`state`/`events` |
| `std/spatial` | `sp:` | Vec3(3-vector) / Quat(w,x,y,z) / SE(3) `{q,t}` / tf-tree / shape | tf-tree 缓存 `frames`/`root-poses`/`root-of`；shape `kind`（`aabb`/`sphere`/`capsule`） |
| `std/behavior-tree` | `bt:` | node / bb / state hash | node `kind`/`name`/`children`；bb 作用域/变更/快照；state `bb`/`now`/`statuses`/`running`/`cursors`/`starts`/`retry`/`cooldowns` |
| `std/action-contract` | `ac:` | registry / contract hash | contract `precondition`/`invariant`/`effect`/`fallback`/`resources`/`fn`/`freshness`/`spatial-check`/`reasoner-check`/`checks`；registry `actions`/`locks`/`history`/`snapshots` |

命名约定：

- 标准库导出统一 `module-prefix:verb-noun`，谓词以 `?` 结尾，写入/变异以 `!` 结尾；
- 所有值语义更新返回新值，调用方显式接收返回值（线性 ownership 友好）；
- 时间戳使用单调毫秒（`monotonic-ms` / 注入虚拟时钟），不依赖墙钟；
- 规则变量使用 `?name` 符号，通配符 `_` / `?`；
- 未知字段/默认值通过纯查询读取，不抛异常；非法参数返回结构化诊断。

## 6. 错误模型与安全语义

- **统一结果形状**：拒绝/诊断使用结构化 hash，至少包含
  `ok` / `accepted`、`kind`、`reason`、`detail`、`explanation`（按模块需要）；
- **拦截优先于副作用**：`ac:gate-action` 在资源锁、前置条件、新鲜度、空间包络、
  reasoner 冲突、不变量、自定义检查逐项失败时拒绝执行并返回检查列表；
  `ac:execute` 在 `precondition`/`invariant`/`effect` 违例时返回**执行前世界状态**
  （`world`）并把尝试结果放 `attempted-world`，避免污染安全状态；
- **失败恢复**：契约 `fallback` 可为动作 ID 或过程；前置拒绝与后置失败都会触发
  恢复并把结果放在 `fallback-result`（不递归超过深度）；
- **真值维护**：`reasoner:derive` 先剥离旧 `derived` 事实、再重算规则不动点；
  前提撤销后衍生事实自动回收，解释链同步清空；
- **资源互斥**：`ac:acquire!`/`ac:unlock!` 维护 `resource -> owner` 锁表；
  `ac:gate-action` 对不同 owner 返回 `resource-conflict`；
- **热更新可回滚**：`ac:learn!` 失败时返回原 registry 且 `evo-life:propose!`
  通过 `mutate:snapshot/restore` 回滚工作区；成功时推入 registry 快照供
  `ac:rollback!` 显式撤销。

## 7. 与 `std/evo-lifecycle` / `std/hot-update` 的集成接口

1. 失败/惊奇事件生成 `feedback`（`exec`/`metrics`/`failure`/`action`），可携带
   调用方反馈；`ac:learn!` 也接受 `refine` 过程与 `replay` 沙箱重放校验；
2. 候选包含 `contract-id`、`spec`、`bind-name`、`bind-body`；重放通过后调用
   `evo-life:track!` 与 `evo-life:propose!`（`threshold`/`budget`/`now-ms`/
   `half-life-ms`/`ttl-ms`/`last-good`），使用 `gate` 与 `contract` 门禁；
3. KEEP 且 `accepted=true` 时把候选契约写入 `ac:registry` 并返回新 lifecycle；
   SKIP/ROLLBACK 保留原 registry 并返回决策记录/解释；
4. 生命周期后续可调用 `evo-life:consolidate!`（经 `ac:consolidate!`）提升稳定
   绑定，`evo-life:sweep!` 淘汰过期 `fast` 绑定并回退 last-good；
5. `ac:hot-update-status` 暴露 `hot-update:health`，AOT 热更新与 `mutate:rebind`
   原子切换共享同一工作区快照/恢复语义；轨迹可通过
   `evo-life:export-trajectories` 导出审计。

## 8. 延迟预算与实时性

目标：典型规模（200 条世界事实 + 30 条推导规则 + 20 节点行为树 + tf-tree
空间校验）下单次 tick **p99 < 1 ms**（支撑 100 Hz+ 控制环路）。

| 模块 / 路径 | 单次预算（参考） | 设计措施 |
|---|---:|---|
| `ws:value` / `ws:fact` 查询 | ≤ 0.05 ms | `by-entity`/`by-pred` 索引，直接桶查询，无 filter 构造 |
| `reasoner:incremental!` 稳态 | ≤ 0.05 ms | 无 delta 且规则/不变量 epoch 未变时跳过全量重推，仅返回缓存 derived；谓词索引加速推导 |
| `tg:freshness` / 有界历史 | ≤ 0.03 ms | 环形缓冲固定上限，无隐式堆增长，纯算术 |
| `sp:tf-lookup` 静态多跳 | ≤ 0.10 ms | `tf-add!` 缓存 `root-poses`/`root-of`，lookup 退化为两个 SE(3) 组合 |
| `sp:inside?` / 碰撞距离 | ≤ 0.05 ms | AABB/Sphere 闭式判断，Capsule 线段算法 |
| 20 节点行为树 tick | ≤ 0.30 ms | 克隆一次工作状态后原地更新、共享 tick 上下文、响应式节点短路/halt |
| `ac:gate-action` 组合检查 | ≤ 0.30 ms | 逐项短路，仅对启用的 freshness/spatial/reasoner 检查接线 |
| **组合 tick（基准）** | **< 0.60 ms 目标，门禁 < 1 ms** | `tests/bench/embodied_tick.aura` + `perf_gate.py` 的 `embodied.tick_p99_ms` |

门禁方式：基准以 5 轮 × 200 次 tick 采样，取每轮 p99 的中位数，要求
`< 1_000_000 ns`；使用 `CLOCK_MONOTONIC`（FFI `clock_gettime`）避免毫秒时钟
量化；初始世界构建与规则不动点在测量前完成。

## 9. W0–W4 交付映射

| Issue | 交付 | 验证 |
|---|---|---|
| #6216 | 本 RFC + SlimSurface/生态边界 | docs 门禁、layering、SlimSurface |
| #6217 | `std/world-state` + type + suite | `tests/suite/world_state_facts.aura` |
| #6218 | `std/reasoner` + type + suite | `tests/suite/reasoner_derive.aura` |
| #6219 | `std/temporal-guard` + type + suite | `tests/suite/temporal_guard_clock.aura` |
| #6220 | `std/spatial` + type + suite | `tests/suite/spatial_geometry.aura` |
| #6221 | `std/behavior-tree` + type + suite | `tests/suite/behavior_tree_tick.aura` |
| #6222 | `std/action-contract` + type + suite | `tests/suite/action_contract_gate.aura` |
| #6223 | 无硬件端到端试点 | `examples/embodied-commonsense/pilot.aura` + `tests/python/process/test_embodied_commonsense_pilot.py` |
| #6224 | 亚毫秒基准/INDEX/类型/文档/门禁 | `tests/bench/embodied_tick.aura`、`perf_gate.py`、`docs/stdlib/embodied-commonsense.md` |
