# GC 分阶段可观测性与每周期归因（#6086 G2）

本文档定义 Aura 运行时 GC 的统一观测口径，供 v0.3.11 GC 优化路线（#6084、G3–G7）复用。

## 1. STW 与非 STW 口径

- **STW 停顿口径**：`phase="total"` + `phase="safepoint_timeout"`。
  - `query:gc-pause-stats` 中的 `gc-stw-count` / `gc-stw-total-us` / `gc-stw-p50-us` / `gc-stw-p95-us` / `gc-stw-p99-us` / `gc-stw-max-us` / `gc-stw-ratio-bps` 按此口径统计。
  - 既有 `gc-pause-count` / `gc-pause-total-us` / `gc-pause-p50-us` / `gc-pause-p95-us` / `gc-pause-p99-us` / `gc-pause-p999-us` 统计 `phase="total"`，保持向后兼容。
- **STW 内分阶段**：`safepoint`、`safepoint_timeout`、`roots`、`mark`、`sweep`、`compact`、`malloc_trim`，均记录 `*-count`、`*-us`、`*-max-us`。
- **GC 相关但非 STW**：`closures_after_stw`、`envframes_after_stw`（在 `tw_stw_release` 之后执行，但持有分片锁），单列为 `gc-after-stw-*` 及 `gc-after-stw-lock-us`。

## 2. 固定桶无锁直方图

`src/core/gc_pause_trace.hh` 中的 `PauseHistogram` 采用纯 C++ 标准库、无锁 relaxed 原子固定桶（0–63 µs 逐微秒精确分桶；64 µs–16.78 s 每倍频 64 子桶，线性插值计算分位数）：
- 热路径仅一次 `fetch_add(1, relaxed)`，无互斥锁争用。
- 分位数（P50 / P95 / P99 / P99.9）与离线全量解析 `AURA_GC_TRACE` 误差 ≤ 1%。

## 3. 每周期归因

增量 GC 每个新周期分配单调递增的 `cycle_id` 与类型 `cycle_type`（`"full"` 或 `"minor"`）：
- 开启 `AURA_GC_TRACE` 时，增量 GC 切片事件附带 `"cycle_id"` 与 `"cycle_type"`。
- `query:gc-pause-stats` 暴露 `gc-cycles-full`、`gc-cycles-minor`、`gc-slices-per-cycle-x100`、`gc-max-slices-per-cycle`、`gc-last-cycle-id`、`gc-last-cycle-slices`。
- RequestArena 指标额外暴露 `arena-promote-ratio-bps` 与 `arena-reclaim-ratio-bps`（万分比）。

## 4. 离线汇总脚本

```bash
AURA_GC_TRACE=/tmp/gc.jsonl aura your_workload.aura
python3 scripts/summarize_gc_trace.py /tmp/gc.jsonl
python3 scripts/summarize_gc_trace.py --json /tmp/gc.jsonl
```
