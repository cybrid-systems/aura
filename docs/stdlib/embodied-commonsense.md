# 具身常识层标准库使用指南

v0.3.17 的六个 `std/` 模块都是纯 Aura 值语义实现，零新增内核原语，带
`.aura-type` 签名；所有时间输入可注入 mock clock，适配无硬件仿真与 CI。

设计边界与生态对标见
[`docs/rfc-v0.3.17-embodied-commonsense-stdlib.md`](../rfc-v0.3.17-embodied-commonsense-stdlib.md)。

## 快速开始

```lisp
(require "std/world-state" all:)
(require "std/reasoner" all:)
(require "std/temporal-guard" all:)
(require "std/spatial" all:)
(require "std/behavior-tree" all:)
(require "std/action-contract" all:)
```

### 1. 世界状态 `std/world-state`

```lisp
(define ws0 (ws:assert! (ws:empty) "cup" "on" "table"
                        (hash "ts" 0 "ttl" 5000 "confidence" 0.9)))
(define ws1 (ws:assert! ws0 "table" "near" "robot" (hash "ts" 0)))
(ws:value ws1 "cup" "on")                    ; => "table"
(ws:path ws1 "cup" "robot")                  ; => ("cup" "table" "robot")
(ws:expire! ws1 6000)                        ; TTL 到期并追加 expire delta
```

- 同一三元组默认按置信度覆盖（新置信度 ≥ 旧值才覆盖；`"policy" "latest"` 强制最新）。
- `ws:snapshot` / `ws:restore!` 用于规划前 what-if 推演，不污染真实状态。
- `ws:subscribe` 记录带过滤器的变更通知；`ws:delta` 供 reasoner 增量消费。
- 场景图关系默认为 `on/inside/holding/near/contains/connected/adjacent/at/in`。

### 2. 符号推导 `std/reasoner`

```lisp
(define rs
  (reasoner:rule!
    (reasoner:make (hash "max-steps" 64)) "r-reach"
    (hash "when" (list (list '?x "on" '?y) (list '?y "near" '?r))
          "then" (list '?x "reachable-by" '?r)
          "priority" 10)))
(define out (reasoner:derive rs ws1 (hash)))
(define rs2 (hash-ref out "reasoner"))
(define w2 (hash-ref out "world"))
(reasoner:explain rs2 w2 (list "cup" "reachable-by" "robot"))
```

- 支持多前提联合、否定即失败 `(list 'not (list ...))`、`guard` 过程、优先级；结论
  自动标记 `derived` 并由 `derive` 做真值维护（前提撤销时回收）。
- `reasoner:incremental!` 在无 delta 且规则 epoch 未变时跳过重推；`reasoner:invariant!`
  声明冲突不变量，`reasoner:conflicts` / `derive` 返回结构化冲突与解释链。
- `std/reasoner` 不替代 `std/rule`：后者只改代码 AST。

### 3. 时序守卫 `std/temporal-guard`

```lisp
(define clk (tg:clock-advance (tg:make-clock 0) 350))
(tg:fresh-within? 100 300 clk)               ; => #t
(tg:freshness 100 200 clk)                   ; 结构化 stale/fresh 诊断
(define h (tg:push! (tg:history (hash "limit" 16)) 350 #t))
(tg:sustained-for? h #t 250 clk)             ; 持续窗口防抖
(tg:count-within? h #t 300 clk)              ; 窗口内计数
(tg:always-within h #t 300 clk)
(tg:eventually-within h #t 300 clk)
(tg:until h left-pred right-pred 300 clk)
```

看门狗：`tg:watchdog` → `tg:watchdog-heartbeat` / `tg:watchdog-start-task` /
`tg:watchdog-tick`，超时只触发一次回调并记录 `events`；无 `sleep`，完全确定性。

### 4. 空间与 tf `std/spatial`

```lisp
(define q (sp:quat-from-axis-angle (sp:vec3 0 0 1) 0.5))
(define pose (sp:se3 q (sp:vec3 1 0 0)))
(define inv (sp:se3-inverse pose))
(sp:se3-near? (sp:se3-compose pose inv) (sp:se3-identity) 1.0e-9)

(define tf (sp:tf-add! (sp:tf-add! (sp:tf-make) "world" #f (sp:se3-identity) (hash))
                       "base" "world" pose (hash)))
(define lk (sp:tf-lookup tf "base" "world"))
(sp:se3-transform-point (hash-ref lk "transform") (sp:vec3 1 2 3))
```

- `sp:quat-*` 含 `slerp`、欧拉/轴角互转；`sp:tf-add!` 检测环路与缺失父 frame，
  并缓存 root pose；动态变换可用 `"static" #f "ts" ...` 与 lookup 的
  `"now"/"max-age-ms"` 校验新鲜度。
- 形状 `sp:aabb` / `sp:sphere` / `sp:capsule` 支持 `sp:intersects?`、`sp:distance`、
  `sp:inside?`/`sp:in-zone?`；`sp:check-limit` 与 `sp:check-velocity/angular-velocity/
  torque/joint/clearance` 返回结构化限位诊断。

### 5. 行为树 `std/behavior-tree`

```lisp
(define tree
  (bt:sequence "root"
    (list (bt:condition "ready" (lambda (ctx) #t))
          (bt:action "go" (lambda (ctx) #t)))))
(define st (bt:tick tree (bt:make-state (hash "now" 0))))
(bt:last-status st)                          ; "success"
(bt:export-mermaid tree st)                  ; graph TD ...
(bt:export-json tree st)                     ; 状态快照 JSON
```

- 节点：`bt:sequence` / `bt:selector` / `bt:reactive-sequence` /
  `bt:reactive-selector` / `bt:parallel`（成功/失败阈值）/ `bt:condition` /
  `bt:action` / `bt:async-action`。
- 装饰器：`bt:retry` / `bt:timeout` / `bt:inverter` / `bt:guard` / `bt:cooldown`；
  reactive 抢占、guard/timeout 失效能触发 `bt:halt!` 清理运行中的 Fiber/回调。
- 黑板：`bt:bb` / `bt:bb-push-scope` / `bt:bb-pop-scope` / `bt:bb-set` /
  `bt:bb-get` / `bt:bb-changes` / `bt:bb-snapshot` / `bt:bb-restore!`；
  `bt:bb-from-ws` / `bt:bb-to-ws` / `bt:bb-merge-ws` 与世界状态桥接。
- 回调上下文 `ctx` 为 tick 周期内有效的 hash（`bb`/`now`/`node`/`state`）；需要跨
  tick 保存请显式拷贝需要的字段。

### 6. 动作契约与安全网关 `std/action-contract`

```lisp
(define reg
  (ac:define! (ac:make) "pick"
    (hash "resources" (list "left-gripper")
          "fallback" "recover"
          "precondition" (lambda (ctx) #t)
          "invariant" (lambda (ctx) #t)
          "effect" (list (hash "op" "assert" "entity" "cup"
                               "predicate" "held" "value" #t))
          "freshness" (hash "sensor" "camera" "max-age-ms" 100)
          "spatial-check" (hash "keep-out" (sp:sphere (sp:vec3 0 0 0) 0.2))
          "fn" (lambda (ctx)
                 (hash "ok" #t
                       "world" (ws:assert! (hash-ref ctx "world")
                                           "cup" "held" #t (hash "ts" 1)))))))

(ac:gate-action reg "pick" (hash "world" ws1 "now" 500
                                 "timestamps" (hash "camera" 450)
                                 "position" (sp:vec3 0.4 0 0)
                                 "reasoner" rs2))
(ac:execute reg "pick" ctx)
```

- 拒绝返回 `accepted: #f`、`kind`（`precondition`/`invariant`/`post-invariant`/
  `effect`/`resource-conflict`/`stale-data`/`spatial`/`reasoner-conflict`/`check`）、
  `reason` 与完整 `explanation.checks`；`ac:execute` 后置违例返回执行前 `world`。
- 资源锁：`ac:acquire!` / `ac:unlock!` / `ac:locks`。
- 经验固化：`ac:learn!` 接收 `candidate`（或 `refine`）、`replay`、`lifecycle`，
  经 `evo-life:propose!` 有界写入与门禁后把契约写入 registry；拒绝回滚工作区，
  可用 `ac:rollback!` 显式撤销契约；`ac:consolidate!` 承接生命周期巩固。

## 端到端试点

```sh
AURA_SANDBOX=off AURA_PATH=lib ./build/aura --quiet --preset dev - <<'EOF'
(load "examples/embodied-commonsense/pilot.aura")
(display (json-encode (embodied-commonsense-pilot-report))) (newline)
EOF
```

或运行 `tests/python/process/test_embodied_commonsense_pilot.py`。试点无网络/真机，
固定 seed 与虚拟时钟，覆盖世界建模、tf、规则导出、传感器过期、打滑防抖、危险动作
拦截、行为树回退与常识规则热更新后再拦截。

## 性能门禁

```sh
AURA_SANDBOX=off AURA_PATH=lib ./build/aura --quiet tests/bench/embodied_tick.aura
python3 tests/bench/perf_gate.py --output perf-report.json
```

`embodied_tick.aura` 固定测量 200 条基础事实 + 30 条规则 + 20 节点行为树 +
tf-tree 空间校验的单次 tick；5 轮 × 200 次采样，取轮 p99 中位数，要求
`< 1 ms`。`perf_gate.py` 将其登记为 `embodied.tick_p99_ms` 并在指标缺失或越线时
阻断 CI。基线尚无历史样本时该指标在报告中为 `record-only`，但 1 ms 目标由
`measure_embodied()` 内联强制。
