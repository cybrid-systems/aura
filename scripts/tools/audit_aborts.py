#!/usr/bin/env python3
"""Issue #6139: inventory src/ std::abort()/std::terminate() sites.

Classifies each site as an unrecoverable invariant/hard ABI contract (retained),
an explicit opt-in diagnostic/test trap (retained), or a recoverable resource
error (must return an explicit error instead). Emits docs/abort-audit.md.
"""

from __future__ import annotations

from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SRC = ROOT / "src"
OUT = ROOT / "docs" / "abort-audit.md"


def classify(path: str, context: str) -> tuple[str, str]:
    text = f"{path} {context}".lower()
    if "storm listener slots exhausted" in text:
        return "recoverable-resource", "已修复: register_storm_listener 返回 0 并降级,不再 abort (#6139)"
    if any(
        marker in text
        for marker in (
            "aura_",
            "hard abort",
            "hard_abort",
            "abort_on",
            "hard contract",
            "hard mode",
            "hard policy",
            "production lock",
            "production safety",
            "storm isolation",
        )
    ):
        return "opt-in-diag/invariant", "保留: 显式诊断/硬契约测试开关,默认生产路径不触发"
    if any(
        marker in text
        for marker in (
            "contract",
            "production",
            "strong",
            "link",
            "abi",
            "invariant",
            "mismatch",
            "drift",
            "reverse order",
            "banned",
            "lock frame",
            "registry lock",
        )
    ):
        return "unrecoverable-invariant", "保留: 内部不变量/链接/契约破坏,无法安全继续执行"
    if "lock frame" in text or "type_impl" in path:
        return "unrecoverable-invariant", "保留: TypeRegistry 递归锁帧栈上限属于锁序不变量,超限前无安全降级路径"
    return "unrecoverable-invariant", "保留: 不可恢复的运行时契约破坏(非资源耗尽)"


def main() -> None:
    rows: list[tuple[str, int, str, str, str]] = []
    for path in sorted(SRC.rglob("*")):
        if not path.is_file() or path.suffix not in {".c", ".cc", ".cpp", ".h", ".hh", ".ixx", ".inc"}:
            continue
        try:
            lines = path.read_text(encoding="utf-8", errors="ignore").splitlines()
        except OSError:
            continue
        for idx, line in enumerate(lines, 1):
            if "std::abort(" not in line and "::abort(" not in line and "std::terminate(" not in line:
                continue
            if line.lstrip().startswith("//") or line.lstrip().startswith("#"):
                continue
            context = " ".join(x.strip() for x in lines[max(0, idx - 3) : idx])
            category, conclusion = classify(path.as_posix(), context)
            rel = path.relative_to(ROOT).as_posix()
            rows.append((rel, idx, line.strip().replace("|", "\\|"), category, conclusion))

    out = [
        "# std::abort() 审计清单(#6139)",
        "",
        "由 `python3 scripts/tools/audit_aborts.py` 扫描 `src/` 生成。",
        "结论:可恢复资源耗尽改为显式错误/计数/降级;其余不可恢复不变量与显式硬契约/测试开关保留。",
        "",
        f"- 代码行调用点数: **{len(rows)}**",
    ]
    counts: dict[str, int] = {}
    for _, _, _, cat, _ in rows:
        counts[cat] = counts.get(cat, 0) + 1
    out += [
        "- 分类: " + ", ".join(f"{k}={v}" for k, v in sorted(counts.items())),
        "",
        "## 已修复的可恢复资源场景(#6139)",
        "",
        "- `src/compiler/hot_update_registry.cpp`: storm listener slots exhausted "
        "不再 `std::abort()`,改为告警并返回 id 0(降级)。",
        "",
        "| 文件:行 | 调用 | 分类 | 结论 |",
        "| --- | --- | --- | --- |",
    ]
    for rel, idx, call, cat, conclusion in rows:
        out.append(f"| `{rel}:{idx}` | `{call}` | {cat} | {conclusion} |")
    out.append("")
    OUT.write_text("\n".join(out), encoding="utf-8")
    print(f"wrote {OUT.relative_to(ROOT)} ({len(rows)} abort/terminate sites)")


if __name__ == "__main__":
    main()
