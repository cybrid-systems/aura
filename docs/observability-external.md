# External observability (Issue #5409)

Aura can be observed from outside the process with stock Linux system tools;
no business code, metrics endpoint or logging hook is required.

## Build shape

Release, RelWithDebInfo and MinSizeRel builds add
`-fno-omit-frame-pointer` and (on x86) `-mno-omit-leaf-frame-pointer`.
`aura` is linked with `-rdynamic`, so the ELF symbol table contains the
interpreter/runtime entry points even when LLVM is not found at configure
time. Disable the frame-pointer policy with `-DAURA_FRAME_POINTERS=OFF` if a
build must keep the old prologues.

## JIT names: `/tmp/perf-<pid>.map`

```sh
AURA_PERF_MAP=1 perf record -F 99 -g -- aura --jit program.aura
perf report
```

With `AURA_PERF_MAP=1`, every JIT-compiled Aura function is appended to the
standard perf map as `Lisp:<name>`:

```
7f3c2a001000 1000 Lisp:fib
7f3c2a002000 1000 Lisp:loop
```

Perf and FlameGraph resolve those addresses directly; without the map, JIT
frames appear as anonymous executable pages. The map is opt-in and never
written on a normal run.

## USDT probes

The binary carries SystemTap-compatible probes in `.note.stapsdt`:

| Probe | Fires |
| --- | --- |
| `aura:fiber__spawn` | a fiber is created |
| `aura:fiber__yield` | a fiber yields |
| `aura:fiber__resume` | a fiber is resumed |
| `aura:channel__wait_enter` / `channel__wait_exit` | a channel send/receive parks |
| `aura:gc__start` / `gc__end` | a full GC cycle |
| `aura:http_post__start` / `http_post__end` | an `http-post` call |
| `aura:require_eval__start` / `require_eval__end` | one module load / require |

Attach with bpftrace, for example:

```sh
bpftrace -e 'usdt:/path/to/aura:aura:gc__start { @gc = count(); }'
readelf -n /path/to/aura | grep -A4 stapsdt
```

Without a tracer the probe site is one NOP. On non-Linux targets the macros
compile to nothing, so the same sources keep building.

## 性能排查（Issue #5720）

服务出现 p99 抖动、内存增长或 worker 吞吐下降时，可直接通过进程内指标与 Prometheus `/metrics` 定位到具体阶段、分配热点与阻塞 fiber：

### 1. 结构化性能快照：`(engine:metrics 'perf)`

```scheme
(define p (engine:metrics 'perf))
(hash-ref p "pause")       ; STW 各阶段与 arena 提升 HDR 直方图（1 us..10 s，含 p50/p99/p999/max）
(hash-ref p "alloc")       ; 按类型（pair/string/vector/closure/bytes）分配次数与字节，及可选调用点采样
(hash-ref p "fiber-block") ; 按类别（io/channel/offload/blocking）和 (fiber-id, prim) 统计的阻塞时长
```

- **排查 GC / 停顿来源**：查看 `pause.total` 及 `safepoint`、`roots`、`mark`、`sweep`、`compact`、`arena-promote` 的 `p99-us` / `max-us`，并结合 `AURA_GC_TRACE=1`（或 `AURA_GC_TRACE=/tmp/gc.jsonl`）获取逐次停顿与 >1 ms 扩容的 JSONL 时间线。
- **排查分配热点**：先看 `alloc.by-type` 确认占比最高的对象类型；若需定位到具体 Aura 调用点，设置环境变量 `AURA_ALLOC_SAMPLE_RATE=64`（每 64 次分配采一次调用栈，默认关闭开销 < 1%，开启采样开销 < 2%），或在运行时调用 `(engine:metrics "query:perf-sample-rate" 64)`，再读取 `alloc.by-callsite` 查看按采样数排序的调用点与估算分配量。
- **排查 fiber 阻塞**：读取 `fiber-block.by-category` 判断瓶颈属于 `io`、`channel`、`offload` 还是 `blocking`（如 `fiber:sleep` 或外部 FFI `ffi:<symbol>`），再查看 `fiber-block.entries` 直接定位 `fiber-id`、`prim`（原语名）、`total-us` 与 `max-us`。

### 2. serve 模式 Prometheus `/metrics`

启动服务时传入 `--health-port <PORT>`（或环境变量 `AURA_HTTP_PORT=<PORT>`），即可抓取 `http://<host>:<PORT>/metrics`（Prometheus text format 0.0.4）：

| 指标族 | 类型 | 说明 |
| --- | --- | --- |
| `aura_gc_pause_us` | histogram | 按 `phase`（`total`/`safepoint`/`roots`/`mark`/`sweep`/`compact`/`arena_promote`）分桶（1 µs～10 s） |
| `aura_gc_pause_quantile_us` | gauge | 各阶段 HDR `quantile="0.5|0.99|0.999|max"`（µs） |
| `aura_alloc_objects_total` / `aura_alloc_bytes_total` | counter | 按 `type`（`pair`/`string`/`vector`/`closure`/`bytes`）累计分配对象数与字节数 |
| `aura_alloc_callsite_samples_total` | counter | 开启采样后按 `site` 和 `type` 统计的采样命中数 |
| `aura_fiber_block_us` | histogram | 按 `category`（`io`/`channel`/`offload`/`blocking`）统计阻塞耗时分布 |
| `aura_fiber_block_duration_us_total` / `aura_fiber_block_events_total` / `aura_fiber_block_max_us` | counter / gauge | 按 `category`、`prim`、`fiber` 精确归因的阻塞时长、次数与最大单次阻塞 |

OTLP 导出可由三方扩展包（如 `aura-otel`）直接消费上述 `(engine:metrics 'perf)` 或 `/metrics` 数据源。

### 3. 演化生命周期观测：`lifecycle:bindings` / `lifecycle:cone`

生命周期机制不新增公开原语，全部经 `(engine:metrics ...)` 门面观测：

```scheme
(engine:metrics "lifecycle:bindings")        ; define 名 -> 激活观测记录 hash
(engine:metrics "lifecycle:bindings" "f")    ; 仅按 define 名过滤
(engine:metrics "lifecycle:cone" "f")        ; 依赖 cone {found,size,radius,dependent-count,dependents}
```

- `lifecycle:bindings` 默认关闭（`AURA_LIFECYCLE` 未设置/为 `0`）：不分配侧表，热路径仅一次可预测开关判断；`AURA_LIFECYCLE=1` 时按顶层 define 汇总 `activations`、`hits-since-bind`、`last-hit-tick`、`last-hit-ms`、`bound-epoch`、`bound-ms`，表容量沿用 hotness 上限并按 LRU 淘汰，`mutate:rebind` 会重置 `hits-since-bind` 并记录新绑定 epoch。
- `lifecycle:cone` 复用 DefUseIndex 调用关系计算目标 define 的传递依赖 cone；`mutate:rebind` 支持 `:budget N`，超过受影响 cone 预算时结构化拒绝（`rebind-budget-exceeded`）、workspace 不变并写入 `evo:record!` ROLLBACK 记录。

## Regression

`tests/python/process/test_observability.py` checks the perf-map format
and opt-in behavior, the probe notes in the linked binary, and the exported
runtime symbols. `tests/python/process/test_alloc_stats.py` covers `#5713`
GC pause tracing and `#5720` HDR histograms, call-site allocation sampling,
fiber blocking attribution, and `/metrics` Prometheus exposition.
