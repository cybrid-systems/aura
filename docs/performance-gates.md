# #5721 性能门禁设计

PR 与 main 的 push 复用本次构建的 `aura-compiler`。快速子集在一个独立 job 中运行，测量步骤限时 5 分钟，结果进入 `ci-ok`。Nightly 用同一提交在 x86_64 和 arm64 上各自构建，分别保存完整报告。发布流程只依赖 main 的 CI，nightly 的性能回归保留在报告中。

## 负载与判定

| 运行时机 | 被测路径 | 指标和边界 |
|---|---|---|
| PR、main push、nightly | S1 保留 4 万个对象，执行 40 批 cons 分配 | GC 停顿 p99 / 对照耗时、最大停顿 / 对照耗时、停顿时间占比，各设上限 |
| PR、main push、nightly | S2 保留 10 万个对象，4 个 fiber 各处理 40 个请求 | 同 S1，另检查每个请求与停顿重叠的时长的 p99 / 对照耗时，以及服务窗口内每请求回收次数；S2 的对照分母取实测对照耗时与 25 ms 的较大值（服务窗口通常只有一个原生 GC 停顿，约 1.4–1.7 ms，不随解释执行速度缩放；共享 runner 上对照耗时在 13–37 ms 间波动，直接相除会让比值漂移超过 30%） |
| PR、main push、nightly | S2 metered：保留 10 万个对象，500 个请求按 5 ms 固定间隔开环到达（`tests/bench/metered_s2.aura`） | 计量延迟 p99（done − scheduled start，100 ms 窗口）上限；每 100 ms 窗口 GC 占比超过 5% 的次数（pacer 放弃停顿目标的窗口数）上限 |
| PR、main push、nightly | 同一 metered S2 负载，普通运行与 `AURA_GC_ALLOC_ONLY=1` 只分配运行各一次 | 两次子进程 CPU 之比（LBO，下界成本）上限；`AURA_GC_ALLOC_ONLY` 仅用于基准，禁止用于生产 |
| PR、main push、nightly | #5714 单 fiber，保留 5 万个对象，处理 250 个请求 | 每请求回收次数上限，用于捕捉请求 arena 失效 |
| PR、main push、nightly | #5717 的原语和 libc `labs` 热循环 | 解释执行每次迭代耗时 / JIT 每次迭代耗时，两种循环各设下限 |
| PR、main push、nightly | 将同一原语循环编译成 C 并用 `cc -O2` 链接 | JIT 每次迭代耗时 / AOT-C 每次迭代耗时，下限 |
| PR、main push、nightly | 同一 JIT 进程内运行 FFI 循环和等价原语循环 | FFI 每次迭代耗时 / 原语每次迭代耗时，上限 |
| PR、main push、nightly | 同一 JIT 进程内运行注册的 `aura_ext` `id` 循环和等价原语循环（`tests/bench/ext_bench.c`） | `aura_ext` 每次迭代耗时 / 原语每次迭代耗时，上限 |
| PR、main push、nightly | 具身常识层典型 tick（`tests/bench/embodied_tick.aura`）：200 基础世界事实 + 30 条规则 + 20 节点行为树 + tf-tree 空间校验 | `embodied.tick_p99_ms` 为 5 轮 × 200 次单 tick 采样的轮 p99 中位数；硬上限 p99 < 1 ms（100 Hz+ 预算），由 `measure_embodied()` 内联强制；基线无同平台样本时为 record-only |
| nightly | 完整 S1；另记 S2 的 `s2.promotion_rate_pct`（#5735）与 `s2.region_fragmentation_pct`（#5738） | 独立记录完整负载的三项上限；两个扩展指标当前 record-only 直到有同平台 nightly 基线 |
| nightly | #5637 的 1/2/4/8 fiber 逃逸 pair 负载 | 8 × 单 fiber 耗时 / 8 fiber 耗时，下限，校验分配总数 |
| nightly | #5716 的单 worker 调度器，1 万个本地 TCP 连接各有一个挂起的 fiber | 全部挂起后，15 次 20 ms 心跳中最大间隔偏差 / 20 ms，上限，同时检查线程数和连接排空 |
| nightly | S3 单进程连续运行 rebind 和 evo:trial 两小时 | 每 30 秒读子进程 VmRSS，舍弃前 25% 样本，对剩余点做最小二乘拟合，比较 MiB/h 斜率上限 |

S2 固定在进程可用的一个 CPU 上；S1 是单线程负载，不绑定 CPU，避免共享 runner 上某个 vCPU 被抢占时把调度停顿计入单次最大停顿。两者各执行 5 次，先在每次运行内计算分位数和比值，再逐项取中位数。分母来自同一进程、同一份负载里的算术对照循环；S2 因服务窗口只有一个不随解释速度缩放的原生 GC 停顿，分母取实测对照耗时与 25 ms 的较大值。报告保留每轮的原始毫秒数。组建存活集期间的 GC 不计入服务窗口。计算停顿占比和请求归因时，采集器裁剪 GC total 和扩容事件，并对重叠区间取并集。GC 的 mark、sweep 子阶段已经包含在 total 中。请求窗口使用毫秒精度的单调时钟，trace 使用同一时钟的微秒时间戳。

跨执行模式的循环按相同公式计算并校验结果。读钟在程序内部，进程启动、加载 libc 和 C 编译均在计时区间之外。AOT-C 多做迭代以越过时钟分辨率，每个比值都先按调用次数折算。

## 基线与报告

`tests/bench/benchmark_baseline.json` 的 `performance.platforms` 按 Linux 架构保存源码提交、二进制版本、重复次数和各指标的中位数与边界。每个负载大小有独立的指标名。空平台或缺少某项基线时，该项状态为 `record-only`。子进程退出异常、计时缺失、校验和错误、负载未完整运行均是测量失败。

快速指标用同一平台、二进制和代码的 20 份完整 PR 报告生成候选基线。nightly 专属指标可从首份完整 nightly 报告建立初值，后续可用多份报告扩大样本（可跨 nightly 修订，基线记录 `git_shas`）。两组各自记录来源与样本数。上限取观测最大值加 15% 余量，下限取观测最小值减 15% 余量，沿用 #5637 的比值余量。负斜率的余量按绝对值计算。更新基线时应审阅样本，保留其他平台与另一组指标，并用独立样本检验误报。CI 没有自动改写基线的权限。

PR 首次越线时仅重跑受影响的负载，同一指标再次越线才阻断。JSON 保留初测值，Markdown 显示复测值和基线。独立的 `workflow_run` 从本次 CI 的工件中读取数值，在当前提交对应的 PR 上评论。该流程支持 fork PR，只使用默认分支的工作流。Nightly 每完成一个负载就保存结果，后续负载失败时仍可查看已采集的指标。

## 本地复现

在仓库根目录运行。需要 Linux、带 LLVM 的 Aura、C 编译器和 Python。可用 `AURA_BIN` 指向其他构建。完整心跳负载需要至少 20,128 个文件描述符，CI 容器配置为 65,536。

```sh
python3 tests/bench/perf_gate.py --output pr.json --markdown pr.md
AURA_REQUEST_ARENA=0 AURA_S2_USE_ARENA=0 python3 tests/bench/perf_gate.py --output arena-off.json
python3 tests/bench/perf_gate.py --profile nightly --output nightly.json
python3 tests/bench/perf_gate.py --calibrate qualification/*.json
```

最后一条命令向标准输出写入当前平台的 `pr` 或 `nightly` 子项，合入对应平台即可。nightly 始终复用 `pr` 中共有指标的边界，自己的子项只保存完整 S1、扩展比、心跳和浸泡的边界。

## 包能力追踪（#5820）

#5700 的包能力追踪曾让多 fiber 负载的停顿和吞吐退化约 10 倍（#5803）。下面两项只守这条路径，框架与阈值方法仍归 #5721；因为绝对值依赖宿主速度（#5487 的教训），两项都只做同机交替比较：`tests/bench/pkgcaps_ab.py --base <对照构建> --head <被测构建>` 轮换顺序各跑 n≥6 轮。

| 运行时机 | 被测路径 | 指标和边界 |
|---|---|---|
| 改动包栈、fiber 上下文或闭包调用路径的 PR（手动）、nightly 报告 | multi4：4 个 fiber 各做 5 万次 `string-append`（`tests/bench/pkgcaps/multi4.aura`），`AURA_FIBER_PRIVATE_HEAP=0/1`（k0/k1） | 每轮取 `gc_stw` total 最大值；被测 p90 ≤ 对照 p90 × 2，且 ≤ 对照 p90 + 10 ms |
| 同上 | aura-redis 服务器，5 个连接各 1500 个 PING（`tests/bench/fiber_redis_rss.py`） | 被测 ops/s 最小值 ≥ 对照 ops/s 最小值 × 0.7 |

阈值理由：#5803 表中健康基线（2c6b09396）k0/k1 p90 约 6 ms、PING 约 2700 ops/s，退化时 p90 到 110–170 ms（约 17–27 倍）、PING 约 240 ops/s（约 0.09 倍）。健康构建之间 p90 本身在 6–19 ms 波动（1055b8f15 的 k1 p90 为 18.8 ms），所以停顿取「2 倍且不超过 +10 ms」：正常抖动不误报，数量级的回退一定越线。PING 在健康构建之间波动约 5%，0.7 倍留出足够余量，0.09 倍的回退会明确失败。

## 自适应编译门禁（#6038）

- `adaptive.tier2_speedup`: `adaptive_fib.aura` 上 tier JIT 关闭 / 默认自适应的中位墙钟比，阈值 ≥1.3（`tests/bench/perf_gate.py` 内强制）。
- `adaptive.profile_overhead`: `hotness_overhead.aura` 上 `AURA_FEEDBACK_PROFILE=0/1` 中位开销比，阈值 ≤3%。
- `adaptive.warmup_ms`: 同一 fib 负载的默认自适应中位耗时（毫秒），用于记录冷启动/编译开销趋势。
- 复现：`python3 tests/bench/perf_gate.py --output /tmp/perf-report.json`；冷启动持久化缓存：`python3 tests/bench/adaptive_coldstart.py`；文档：`docs/adaptive-jit.md`。

## 具身常识层亚毫秒 tick 门禁（#6224）

- `embodied.tick_p99_ms`: `tests/bench/embodied_tick.aura` 在单进程内构造 200 条基础世界事实（`std/world-state`）、30 条前向链规则（`std/reasoner`，初始不动点在测量前完成，稳态 tick 走 `reasoner:incremental!` 无 delta 快路径）、20 节点行为树（`std/behavior-tree`，根 selector 选中主分支后短路）与 tf-tree/SE(3) 点变换/球形禁入区校验（`std/spatial`），用 FFI `clock_gettime(CLOCK_MONOTONIC)` 计时；5 轮各 200 次 tick，取每轮 p99 的中位数，要求 < 1 ms。`measure_embodied()` 在指标缺失、`pass=false` 或 p99 ≥ 1 ms 时直接失败；基线尚无样本时报告状态为 record-only，待同平台多次报告建立基线。
- 复现：`AURA_SANDBOX=off AURA_PATH=lib ./build/aura --quiet tests/bench/embodied_tick.aura`；`python3 tests/bench/perf_gate.py --output /tmp/perf-report.json`；RFC/用法见 `docs/rfc-v0.3.17-embodied-commonsense-stdlib.md` 与 `docs/stdlib/embodied-commonsense.md`。

## 后续依赖

- `aura_ext` 注册原语的同进程调用开销已接入（#5699 的 ABI 已落地）：`ext.call_ratio` 在同一个 JIT 进程内比较注册的 `id` 与等价内建原语循环，按上限判定。
- #5739 / S4 每 tick 停顿次数与 p50 增长率：运行时已有累计 `gc-pause-count` / `gc-pause-p50-us` 与调度器/pacer 计数器，但基准套件里没有 S4 tick 负载，`alloc_bench.py` 的 S4 是 fiber 扩展比；因此尚未接入 nightly 指标集。
- #5735 私有堆提升率：`query:alloc-stats` 已暴露 `promotion-rate-pct`；已作为 `s2.promotion_rate_pct` 接入 nightly（record-only，待同平台基线）。#5736 编译期消除写入比例：运行时没有对应计数器（只有当前屏障标志字和线性分析计数），暂无法接入。
- #5738 region 碎片率：`query:gc-pause-stats` 已暴露 `gc-region-fragmentation-pct`，已作为 `s2.region_fragmentation_pct` 接入 nightly（record-only）。空闲后 RSS 回落目前只在 `gc_1c2g` 的容器压力夹具里测 `returned_fraction`，nightly 性能 job 不带容器运行时，未接入 nightly。
- 8 fiber 扩展比、S2 计量延迟（开环到达、100 ms 窗口）与 LBO（`AURA_GC_ALLOC_ONLY` 基线）已接入。口径来自 #5743 的 W1–W5 套件；JVM 对照值只进报告，不进门禁。

## 演化生命周期观测门禁(#6202 / #6209)

- 默认关闭(`AURA_LIFECYCLE` 未设置/`0`):`lifecycle:bindings` 不分配侧表,热路径仅一次可预测开关判断;启动时间与未设置环境变量一致(2026-12-25 arm64 实测 3.15 ms vs 3.15 ms,30 次交替中位数)。
- 开启态参考开销(2026-12-25 arm64,1M 次 leaf closure 调用 7 次中位数):解释器 1026 -> 1053 ns/iter(+2.62%),`--jit` 762 -> 779 ns/iter(+2.23%)。
- `mutate:rebind` 稳态延迟:200 callers 下关闭/开启均 1.0 ms/rebind,满足 v0.3.12 ≤5 ms 目标。
- SlimSurface 冻结:`primitive_surface.py --strict` 通过,公开原语计数不高于 W0 基线(445,目标 ≤420 仍在收口)。
- 复现:`python3 tests/bench/lifecycle_overhead.py --iters 1000000 --reps 7 --rebind-reps 300`;聚合观测见 `docs/observability-external.md` §3,设计与试点见 `docs/evo-lifecycle.md`。
