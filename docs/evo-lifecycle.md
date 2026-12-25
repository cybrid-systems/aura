# 演化生命周期（evo-lifecycle）设计文档

> v0.3.16 / #6201（W0）。本文档是 `std/evo-lifecycle` 与内核生命周期观测/预算机制的设计基线。

## 1. 动机与前沿依据

Aura 的热演化（`mutate:rebind` + `std/hot-strategy`）按版本覆盖，只有“新旧版本”两个维度，没有时间维度：临时特化不会随时间衰减或自动回收，长期稳定的改动也不会被周期性巩固。2025–2026 持续学习与快权重研究的共识是 **多时间尺度分层 + 有界在线写入 + 显式遗忘/衰减**。Aura 的活 AST、契约门禁与可回滚 `rebind` 可以作为大模型的“符号快权重”；v0.3.16 把生命周期策略放进标准库 `std/evo-lifecycle`，内核只补极薄机制。

### 1.1 论文与动机归档

| 方向 | 论文 | 对 Aura 的直接动机 |
|---|---|---|
| 多时间尺度嵌套记忆 | Titans / MIRAS、Nested Learning — <https://arxiv.org/abs/2512.24695> | 嵌套快慢记忆按惊奇度触发写入；映射为 `fast` / `consolidating` / `stable` 三层生命周期 |
| 深度在线记忆稳定性 | Stability of deep TTT memories — <https://arxiv.org/abs/2612.29065> | 在线记忆可能发散或静默坍缩；必须限制单步写入上界并保留正遗忘率 → `mutate:rebind` cone 预算硬门禁与 `sweep!` 回收 |
| In-Place TTT 实证 | In-Place TTT 实证研究 — <https://arxiv.org/abs/2612.20740> | 直接把预训练 MLP 当快权重利用率有限；符号快权重需显式的选择与巩固 |
| 自主巩固 / 位置选择 | SEAL — <https://arxiv.org/abs/2506.10943>；Self-Consolidating LM / SCoL — <https://arxiv.org/abs/2605.07076> | 模型自主生成/选择巩固位置 → `evo-life:consolidate!` 按多时间窗命中与门禁结果选择提升 |
| 流式适配与时间感知合并 | WASP — <https://arxiv.org/abs/2611.30134>；Merge before Forget — <https://arxiv.org/abs/2512.23017> | 时间感知缩放平衡新旧知识 → 可插拔衰减策略（半衰期 / TTL / 窗口） |
| 快权重与慢权重 | Learning, Fast and Slow — <https://arxiv.org/abs/2605.12484> | 快权重吸收变化、慢权重保住通用能力 → `fast` 可回收、`stable` 受 `contract:protect` 保护 |
| 时间窗再激活留存 | Time-Incremental CPT — <https://arxiv.org/abs/2609.23916>；Continual Learning from a Year of News — <https://arxiv.org/abs/2612.34737> | 留存取决于后续时间窗是否再次激活 → `window` 衰减策略与巩固的“多时间窗持续命中”条件 |

## 2. 现状审计（基线 `origin/main @ c6c2aeed3`）

### 2.1 可复用的内核与标准库原语

| 能力 | 现有实现 |
|---|---|
| 热替换与回滚 | `mutate:rebind`（`src/compiler/evaluator_primitives_mutate.cpp`）、`(mutate :snapshot)` / `(mutate :restore)`（`mw:snapshot` / `mw:restore`，`src/compiler/evaluator_primitives_ast.cpp`）、`mw:rollback-to` / `mw:rollback-latest`、`rollback-since`、`mw:overlay-*`、`src/core/transaction_guard.hh` |
| 版本与 epoch | `src/compiler/dual_version_table.hh`、`src/core/workspace_epoch.hh`、`src/compiler/hot_update_registry.hh`、`src/core/mutation.ixx` 的 `MutationRecord::timestamp_ms` |
| 观测 | `src/compiler/hotness.hh`（按 `UnitKey{source_id, define_sym, source_node, body_id}` 计数、惰性衰减，聚合暴露为 `(engine:metrics "jit:adaptive")`）、`evo:record!` 与 `src/compiler/evo_log.hh` 世界线（含 `ts_ms`） |
| 标准库策略与门禁 | `lib/std/hot-strategy.aura`、`lib/std/contract.aura`、`lib/std/gate.aura`、`lib/std/feedback.aura`、`lib/std/evo.aura`、`lib/std/evo-core.aura`、`lib/std/evo-meta.aura` |

### 2.2 缺失机制（v0.3.16 补齐）

1. **按 define 可读的激活数据**：`hotness` 只暴露聚合计数，Aura 读不到单个 define 的激活次数与最近命中时间（W1-1 / #6202）。
2. **rebind 依赖 cone 半径与写入预算**：`mutate:rebind` 无法查询本次改动影响的 cone 大小，也没有超限拒绝（W1-2 / #6203）。
3. **时间维度生命周期**：没有绑定级时间衰减、自动回收、离线巩固与轨迹导出（W2/W3 / #6204–#6207）。

## 3. 三层生命周期模型

`std/evo-lifecycle` 用不可变 hash 记录 `binding-life`：

```
name, tier, version, bound-epoch, bound-ms, hits, hits-since-bind,
last-hit-ms, score, half-life-ms, ttl-ms, surprise, rollbacks,
last-good, cone-size
```

- **`fast`**：`evo-life:propose!` 刚写入的临时特化。受惊奇度门控、cone 预算、契约门禁约束；低分且超过 TTL 时由 `evo-life:sweep!` 回收回 last-good。
- **`consolidating`**：在多个时间窗内持续命中、无回滚、通过 gate 的候选，等待离线巩固确认。
- **`stable`**：由 `evo-life:consolidate!` 提升，受 `contract:protect` 保护（只允许指定操作修改），不参与 `sweep!` 自动回收。

生命周期策略全部在标准库（导出前缀 `evo-life:`）；内核仅提供两项零公开原语新增的极薄机制：

1. `(engine:metrics "lifecycle:bindings" [name])`：按 define 名读取激活计数、自上次 rebind 命中数、最近命中 tick/时间与绑定 epoch；默认关闭（`AURA_LIFECYCLE=0`），关闭态热路径仅一次可预测开关判断，不分配侧表。
2. `(engine:metrics "lifecycle:cone" name)`：读取 define 的依赖 cone 大小与依赖名字列表；`mutate:rebind` 支持可选 `:budget N`，在写入前计算受影响 cone，超限则结构化拒绝且 workspace / epoch 不变。

## 4. API 草案

### 4.1 内核（`engine:metrics` 门面，零新增公开原语）

```scheme
(engine:metrics "lifecycle:bindings")          ; define-name -> {activations,hits,hits-since-bind,last-hit-tick,last-hit-ms,bound-epoch,bound-ms}
(engine:metrics "lifecycle:bindings" "f")      ; 仅该 define
(engine:metrics "lifecycle:cone" "f")          ; {size, dependents:[...]}
(mutate :rebind "f" "(lambda (x) (+ x 1))" "summary" :budget 8) ; 超限拒绝
```

### 4.2 标准库 `lib/std/evo-lifecycle.aura`

```scheme
(require "std/evo-lifecycle" all:)
(evo-life:registry)                    ; 空注册表（值语义 hash）
(evo-life:track! reg name opts)        ; 跟踪一个绑定
(evo-life:untrack reg name)
(evo-life:observe! reg)                ; 拉取 lifecycle:bindings 更新分数
(evo-life:decay policy entry now-ms)   ; "half-life" | "ttl" | "window" | 自定义函数
(evo-life:score entry) (evo-life:tier entry) (evo-life:report reg)
(evo-life:surprise feedback)           ; 契约失败 + gate + feedback 指标差值合成
(evo-life:propose! reg name body opts) ; 惊奇度/预算/契约/eval 全通过才 rebind
(evo-life:sweep! reg [now-ms])         ; 过期低分 fast 绑定回收
(evo-life:consolidate! reg opts)       ; 多窗持续命中 -> stable + contract:protect
(evo-life:export-trajectories reg opts); JSON 轨迹，兼容 evo_log schema v2
```

## 5. 依赖顺序与验收指标

### 5.1 前置依赖

- **#6196**（并发 rebind 的 ARM64 内存序与 eval_flat epoch 漏检）、**#6197**（跨 fiber 的 thread_local）、**#6198**（确定性 epoch 回收）、**#6199**（重入与并发内存安全总览）是 W1 并发验收（多 fiber 调用 + 并发 `mutate:rebind` 的 TSan/ASan 无竞争）的前置；这些修复已合入 v0.3.14 主线。

### 5.2 SlimSurface 基线

基线 `docs/generated/primitive-inventory.json`（`origin/main @ c6c2aeed3` 及 v0.3.15 发布树实测）：

| 指标 | 数值 |
|---|---|
| 公开原语 `count` | 445 |
| 冻结计数 `frozen_count` | 452 |
| 目标预算 `target_budget` | 420 |
| 过渡期硬上限 `interim_hard_ceiling` | 547 |

v0.3.16 全程 **零新增公开原语**：新增观测/查询一律经 `engine:metrics` 门面或 `(mutate :op)` / `(query :op)` 分发；`primitive_surface.py --strict` 必须通过且公开计数不高于 445。

### 5.3 验收指标

- 默认关闭生命周期观测时，解释器/JIT 热循环与 `mutate:rebind` 延迟（v0.3.12 目标 ≤5 ms）相对基线无统计显著回退；开启/关闭基准数据记录于 `docs/performance-gates.md` 对应小节与本文档。
- `evo-life:propose!` 低惊奇度、超预算、contract 拒绝时 workspace 不变且拒绝原因可查询。
- `evo-life:sweep!` 只回收过期低分 `fast` 绑定，不影响 `consolidating` / `stable`。
- `evo-life:consolidate!` 巩固前后程序行为等价（gate 差分）；导出轨迹只含过门禁的 KEEP 记录且可被 JSON 解析、与 `src/compiler/evo_log.hh` 世界线 schema v2 兼容。
- 端到端试点闭环（W3-2）指标：fast 绑定数量随时间变化、回收次数、巩固次数、拒绝原因分布、闭环前后正确性，记录于本文档第 6 节。

## 6. 端到端试点结果（W3-2 / #6207）

试点场景位于 `examples/evo-lifecycle/pilot.aura`，由 `tests/suite/evo_lifecycle_pilot.aura` 与 `tests/python/process/test_evo_lifecycle_pilot.py` 复现。场景基于 `weight -> score` 调用链及 `trend` / `meanrev` 策略 define，固定种子 `42` 与固定时钟输入 `0 / 2000 ms`，模拟 `aura-runner` 风格的策略热替换生命周期（不包含任何客户或专有数据）：

1. **惊奇度门控有界写入**：低惊奇度 `propose!`（阈值 0.5）拒绝 `low-surprise`；对 `weight`（cone size=2）设置 `:budget 1` 被预算门禁拒绝 `rebind-budget-exceeded`，workspace 不变；高惊奇度 `propose!` 成功写入 `trend` 为 `fast` 绑定。
2. **时间衰减回收**：`trend` 在后续时间窗不再命中，`sweep! 2000` 衰减分数为 0 且超过 TTL，回退 last-good 并记录 `sweep-expired` ROLLBACK，registry 中回收该 `fast` 绑定。
3. **离线巩固**：`meanrev` 在两个时间窗（`hit-times` 10 / 1500，`window-ms` 1000）持续命中且 `rollbacks=0`，通过 `pilot-gate` 后提升为 `stable` 并由 `std/contract` 保护（直接 `mutate:rebind` 被 `contract-protected` 拒绝）。
4. **轨迹导出**：`export-trajectories` 输出仅含过门禁 KEEP 的 schema v2 JSON 记录（`v=2`、`candidate`、`parent`/`parent-version`、`decision`、`evidence`、`ts_ms`、`decay-score`、`gate` 等），可被 `json-parse` / `edsl-patch` 消费。

实测指标（`examples/evo-lifecycle/pilot.aura`，2026-12-25）：

| 指标 | 结果 |
|---|---|
| fast 绑定数量随时间（t0 → t1 → t2） | 3 → 2 → 1 |
| `sweep!` 回收次数 | 1 (`sweep-expired`) |
| `consolidate!` 巩固次数 | 1 (`stable=1`) |
| 拒绝原因分布 | `low-surprise=1`, `rebind-budget-exceeded=1`, `sweep-expired=1` |
| 闭环前后正确性 | `[6, 6, 14, 9]` → `[6, 6, 14, 9]`（`baseline-match=true`） |
| 导出轨迹 | 2 条，全部 `KEEP` / 过门禁 / schema v2 字段齐全 |
| 关闭态基线 | `AURA_LIFECYCLE` 未开启与开启的试点报告逐字段一致；独立基线程序结果相同 |

## 7. 关闭态性能与观测基准(W4-1 / #6209)

复现命令:

```sh
python3 tests/bench/lifecycle_overhead.py --iters 1000000 --reps 7 --rebind-reps 300
```

环境:2026-12-25,Linux arm64,`build/aura` Release 构建;热循环 `tests/bench/lifecycle_overhead.aura`(1,000,000 次 leaf closure 调用,交替运行取 7 次中位数),rebind 使用 `tests/bench/rebind_fanin.aura`(200 callers × 300 rebinds,进程内 `monotonic-ms`),启动使用空程序 30 次交替中位数。

| 路径 | 关闭(`AURA_LIFECYCLE=0`) | 开启(`AURA_LIFECYCLE=1`) | 结论 |
|---|---|---|---|
| 解释器热循环(`AURA_TIER_JIT=0`) | 1.026 s(1026 ns/iter) | 1.053 s(1053 ns/iter,+2.62%) | 关闭态无侧表/无额外原子写 |
| --jit 热循环 | 0.762 s(762 ns/iter) | 0.779 s(779 ns/iter,+2.23%) | 同上 |
| `mutate:rebind` 稳态延迟(200 callers) | 1.0 ms/rebind | 1.0 ms/rebind | 远低于 v0.3.12 5 ms 目标 |
| 进程启动(空程序,30 次中位数) | 3.15 ms(未设置 3.15 ms) | 3.17 ms | 默认关闭与未设置一致 |
| 公开原语 / SlimSurface | 445 / `primitive_surface.py --strict` OK | 同左 | v0.3.16 全程零新增公开原语 |

关闭态(`AURA_LIFECYCLE` 未设置或 `0`)热路径只执行一次 relaxed 开关读取,不分配侧表、不更新生命周期计数;基准中未设置与显式 `0` 的启动中位数均为 3.15 ms。开启态每次 define 调用额外执行一次 packed relaxed `fetch_add`(同时累计总激活与自上次绑定命中数),最近命中毫秒时间复用 `steady_clock`(与 `monotonic-ms` 同源),表容量与淘汰沿用 hotness 上限。
