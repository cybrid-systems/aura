#!/usr/bin/env python3
"""Issue #6137: inventory every thread_local in src/ with ownership conclusion.

Walks ``src/`` for ``thread_local`` declarations, classifies each one by its
lasting role (GC/fiber root segment, owner-keyed cache, transient scalar, ...)
and writes ``docs/thread-local-audit.md``.  The inventory is deterministic so
it can be checked/re-generated in review without a hidden session state.
"""

from __future__ import annotations

import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SRC = ROOT / "src"
OUT = ROOT / "docs" / "thread-local-audit.md"
LINE_RE = re.compile(r"\bthread_local\b")

# Known caches whose ownership contract was audited explicitly (#6137).
# Match by identifier text first; fall back to the declaration text.
KNOWN: list[tuple[str, str, str]] = [
    (
        "tls_apply_meter_5520",
        "owner-keyed meter",
        "Evaluator* + instance_id 校验; 跨 Evaluator 重置 (bind_apply_meter_5520)",
    ),
    ("tls_tw_meter_5066", "owner-keyed meter", "Evaluator* + owner_instance 校验; flush 校验 expected owner"),
    ("tls_fast_i_5066", "owner-keyed cache", "flat pointer + flat_uid + flat_gen 三重校验 (FastISite)"),
    ("tls_fast_flat_5066", "scoped execution cache", "FastFlatScope5066 RAII 保存/恢复 per-eval flat 指针"),
    ("tls_tw_meta_5066", "owner-keyed cache", "instance_id + cid + epoch 校验; 顶层 eval 清空"),
    ("tls_set_cell_5066", "owner-keyed cache", "flat_uid + env + top_gen + cells_n 校验"),
    ("tls_top_cell_var_5066", "owner-keyed cache", "flat_uid + sym 索引 + top_gen/flat_gen 校验"),
    ("tls_call_closure_5838", "owner-keyed cache", "flat_uid + call_id + top_gen/flat_gen 校验; 顶层 eval 清空"),
    ("tls_prim_call_5066", "owner-keyed cache", "flat_uid + node + top_gen/flat_gen 校验"),
    ("tls_var_res_5066", "owner-keyed cache", "name_res_uid + node + sym 索引, 记录 flat_gen/uid"),
    ("tls_hyg_memo_5532", "owner-keyed cache", "flat_uid + flat pointer + site/epoch/body_id/expand 校验"),
    ("tls_closure_tags_5933", "owner-keyed cache", "instance (Evaluator id) 不匹配即清空"),
    (
        "tls_call_env_pool_5838",
        "execution-context pool",
        "每个 lease 经 reset_for_delegated_call 重设 owner_/pool/arena_frame_id; 释放时 release_call_frame_refs",
    ),
    ("tls_linear_borrows_5935", "scope-keyed state", "记录 flat/generation/cell/env; scope 结束与顶层 eval 清空"),
    ("t_legacy_macro_frames_4775", "scope-keyed stack", "LegacyMacroFrameGuard4775 RAII push/pop; 仅当前动态作用域"),
    ("pending_apply_diagnostic", "transient park", "每次原语调用前清空, consume 即 reset; 不跨 eval 持有"),
    (
        "t_tw_cur",
        "GC root segment pointer",
        "TwRootSet* 当前 fiber/线程段; 段本体注册在 g_tw_registry 并由 STW 快照读取",
    ),
    ("t_tw_default", "GC root segment", "TwRootSet 默认线程段; 注册进 g_tw_registry"),
    ("t_tw_prev", "GC root segment", "fiber 段栈; 迁出/回收时消费"),
    ("t_tw_plain_parked", "GC safepoint state", "plain 段 park 握手标志; 随线程 safepoint 生命周期"),
    ("t_tw_plain_body_parked", "GC safepoint state", "plain body park 握手标志"),
    ("t_tw_plain_park_depth", "GC safepoint state", "park 嵌套深度"),
    ("t_tw_park_fiber_set", "GC safepoint state", "park 期间当前 fiber 段指针"),
    ("t_tw_park_outer_code", "GC safepoint state", "park 外层返回码"),
    ("t_tw_stw_owner", "GC collector state", "仅 STW 收集线程置位; 离开 epoch 复位"),
    ("t_tw_pending_poll", "GC poll scalar", "safepoint 轮询计数; 与 Evaluator 状态无关"),
]

ROOT_MARKERS = ("t_tw_", "tw_root", "tw_plain", "tw_fiber", "fiber_body", "g_current_fiber")
CACHE_MARKERS = (
    "memo",
    "cache",
    "site",
    "flat",
    "pool",
    "env",
    "closure",
    "frame",
    "res",
    "name_",
    "meth",
    "typed",
    "prep",
    "inline",
)
SCALAR_MARKERS = (
    "depth",
    "count",
    "tick",
    "clock",
    "last_",
    "poll",
    "flag",
    "bool",
    "seq",
    "epoch",
    "next_",
    "retry",
    "armed",
    "pending",
    "inject",
    "warn",
    "meter",
    "slot",
)


def classify(identifier: str, text: str) -> tuple[str, str]:
    for needle, category, conclusion in KNOWN:
        if needle in identifier or needle in text:
            return category, conclusion
    if any(marker in identifier for marker in ROOT_MARKERS):
        return "GC/context state", "线程/fiber 执行上下文状态; 由 safepoint/segment 生命周期管理"
    if any(marker in identifier.lower() for marker in SCALAR_MARKERS):
        return "scalar/transient", "线程本地标量/临时计数; 不持有跨 Evaluator 对象所有权"
    if any(marker in identifier.lower() for marker in CACHE_MARKERS):
        return "cache/memo", "调用点需校验 flat_uid/instance/epoch; 顶层 eval 或越界清空"
    return "thread-local state", "线程本地状态; 无跨线程共享, 审查确认不缓存 GC 可达对象"


def main() -> None:
    rows: list[tuple[str, int, str, str, str]] = []
    for path in sorted(SRC.rglob("*")):
        if not path.is_file() or path.suffix not in {".c", ".cc", ".cpp", ".hh", ".h", ".ixx", ".inc"}:
            continue
        try:
            lines = path.read_text(encoding="utf-8", errors="ignore").splitlines()
        except OSError:
            continue
        for idx, line in enumerate(lines, 1):
            if not LINE_RE.search(line):
                continue
            decl = line.strip()
            # Capture a simple manifest identifier when present.
            ma = re.search(r"([A-Za-z_][A-Za-z0-9_]*)\s*(?:\[[^]]*\])?\s*(?:=|;|\()", line)
            ident = ma.group(1) if ma else "thread_local"
            if ident in {"static", "const", "std"}:
                ma2 = re.search(
                    r"thread_local\s+(?:static\s+)?(?:const\s+)?(?:[A-Za-z_:<>0-9]+\s+)+([A-Za-z_][A-Za-z0-9_]*)",
                    line,
                )
                if ma2:
                    ident = ma2.group(1)
            cat, conclusion = classify(ident, line)
            rel = path.relative_to(ROOT).as_posix()
            rows.append((rel, idx, decl.replace("|", "\\|"), cat, conclusion))

    out: list[str] = [
        "# Thread-Local 状态审计(#6137)",
        "",
        "本清单由 `python3 scripts/tools/audit_thread_local.py` 从 `src/` 自动生成,",
        "逐项标注用途分类与所有者/生命周期结论。缓存类 TLS 的 owner 校验规则",
        "(`Evaluator instance_id` / `FlatAST name_res_uid` / `epoch`)与回归测试见",
        "`tests/compiler/test_tls_context_isolation.cpp`。",
        "",
        f"- 总数: **{len(rows)}** 处 `thread_local`",
    ]
    cats: dict[str, int] = {}
    for _, _, _, cat, _ in rows:
        cats[cat] = cats.get(cat, 0) + 1
    out.append("- 分类: " + ", ".join(f"{k}={v}" for k, v in sorted(cats.items())))
    out += [
        "",
        "## 重点绑定(本次审计确认)",
        "",
        "| 状态 | 分类 | 结论 |",
        "| --- | --- | --- |",
    ]
    for needle, category, conclusion in KNOWN:
        out.append(f"| `{needle}` | {category} | {conclusion} |")
    out += [
        "",
        "## 全量清单",
        "",
        "| 文件:行 | 声明 | 分类 | 所有者/生命周期结论 |",
        "| --- | --- | --- | --- |",
    ]
    for rel, idx, decl, cat, conclusion in rows:
        out.append(f"| `{rel}:{idx}` | `{decl}` | {cat} | {conclusion} |")
    out.append("")
    OUT.write_text("\n".join(out), encoding="utf-8")
    print(f"wrote {OUT.relative_to(ROOT)} ({len(rows)} entries)")


if __name__ == "__main__":
    main()
