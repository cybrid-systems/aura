#!/usr/bin/env python3
"""LSP request latency over a synthetic file (#5351 / #5352).

Every data point is one fresh `aura lsp` process: initialize, didOpen, wait
for the first publishDiagnostics, then time one request and close.  The
reported number is the median over --runs processes, which is what the issue
asks for; a rebuild in the same process would hide the cold path.

    python3 tests/bench/lsp_latency.py            # print the table
    python3 tests/bench/lsp_latency.py --check    # fail on the issue targets
    python3 tests/bench/lsp_latency.py --issue 5545
        # 10k-file references/rename (2nd request on) and a 10k-comment
        # index rebuild. Prints the pre-change baseline and this binary.

Targets (issue #5351/#5352): definition/hover <= 20 ms, completion <= 100 ms,
references <= 100 ms, documentSymbol <= 60 ms, foldingRange <= 30 ms at 20002
lines; every 4x-line step <= 5x for all of them.

Targets (issue #5545, --issue 5545): on a 10_000-file workspace, references
and rename P99 < 100 ms from the second request on (the server still returns
at most 2000 workspace files); a 10_000-line comment file's index rebuild,
measured as textDocument/documentSymbol after didChange, median < 10 ms.
"""

from __future__ import annotations

import argparse
import statistics
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tests" / "python" / "process"))

from lsp_protocol import Client  # noqa: E402

SIZES = (312, 1250, 5000)  # 1250 / 5002 / 20002 lines
# Which issue owns each row's absolute target. The weekly CI lane runs
# --issue 5351: its four requests keep their absolute limits, while the
# #5352 rows (documentSymbol/foldingRange/selectionRange/documentHighlight)
# are still measured and printed but not enforced there -- the shared
# 4-core runner is ~10x slower than the box these targets were set on
# (completion 7 ms local vs 81 ms on the runner), and #5352 is closed.
ISSUE_OF = {
    "definition": 5351,
    "hover": 5351,
    "references": 5351,
    "completion": 5351,
    "documentSymbol": 5352,
    "foldingRange": 5352,
    "selectionRange": 5352,
    "documentHighlight": 5352,
}

TARGETS_MS = {
    "definition": 20.0,
    "hover": 20.0,
    "references": 100.0,
    "completion": 100.0,
    "documentSymbol": 60.0,
    "foldingRange": 30.0,
    "selectionRange": 60.0,
    "documentHighlight": 60.0,
}


def gen(n: int) -> str:
    lines = ['(require "std/string" all:)', ""]
    for i in range(n):
        prev = f"(syn-f{i - 1} (+ x 1))" if i else "x"
        lines += [
            f"; synthetic function {i}",
            f"(define (syn-f{i} x)",
            "  (let ((y (* x 2)))",
            f"    (if (> y 100) y {prev})))",
        ]
    return "\n".join(lines) + "\n"


def call_site(text: str, n: int) -> tuple[int, int]:
    lines = text.split("\n")
    needle = f"(syn-f{n - 2} "
    for idx in range(len(lines) - 1, -1, -1):
        col = lines[idx].find(needle)
        if col >= 0:
            return idx, col + 1
    raise AssertionError("call site not found")


def one(client_method: str, text: str, pos: tuple[int, int] | None, root: str) -> float:
    path = Path(root) / "syn.aura"
    path.write_text(text, encoding="utf-8")
    client = Client()
    client.initialize(caps={}, root=Path(root).as_uri())
    client.did_open(path.as_uri(), text)
    started = time.perf_counter()
    while time.perf_counter() - started < 30:
        if any(f.get("method") == "textDocument/publishDiagnostics" for f in client.pump(0.05)):
            break
    params: dict = {"textDocument": {"uri": path.as_uri()}}
    if pos is not None:
        params["position"] = {"line": pos[0], "character": pos[1]}
    if client_method == "textDocument/references":
        params["context"] = {"includeDeclaration": True}
    if client_method == "textDocument/completion":
        params["position"]["character"] += 3
    started = time.perf_counter()
    client.send({"jsonrpc": "2.0", "id": 99, "method": client_method, "params": params})
    reply = None
    while time.perf_counter() - started < 60 and reply is None:
        for frame in client.pump(0.001):
            if frame.get("id") == 99:
                reply = frame
    elapsed = (time.perf_counter() - started) * 1000.0
    client.close()
    return elapsed


def measure(method: str, text: str, pos: tuple[int, int] | None, runs: int) -> float:
    return statistics.median(one(method, text, pos, tempfile.mkdtemp(prefix="lsplat-")) for _ in range(runs))


REQUESTS = (
    ("textDocument/definition", "definition", True),
    ("textDocument/hover", "hover", True),
    ("textDocument/references", "references", True),
    ("textDocument/completion", "completion", True),
    ("textDocument/documentSymbol", "documentSymbol", False),
    ("textDocument/foldingRange", "foldingRange", False),
    ("textDocument/selectionRange", "selectionRange", True),
    ("textDocument/documentHighlight", "documentHighlight", True),
)


# Measured on bcf7af598 (before this cache) with the same harness, one
# `aura lsp` process, AURA_LSP_DEBOUNCE_MS=60000, aarch64. Samples are the
# requests after the first. Comment samples are documentSymbol after didChange
# on a 10_000-line comment buffer (the index rebuild, not the 300 ms debounce).
BEFORE_LSP_BASELINE_MS = {
    "references_ms": (26.0, 24.9, 21.6, 16.6, 16.5, 21.8, 21.4),
    "rename_ms": (24.1, 27.7, 22.9, 27.3, 23.1, 27.3, 29.3),
    "comment_ms": (21.2, 21.1, 19.8, 17.7, 17.5, 16.4),
}


def percentile(samples: list[float], pct: float) -> float:
    ordered = sorted(samples)
    if not ordered:
        return float("nan")
    rank = round((pct / 100.0) * (len(ordered) - 1))
    rank = max(0, min(len(ordered) - 1, int(rank)))
    return ordered[rank]


def timed_request(client: Client, rid: int, method: str, params: dict, timeout: float) -> tuple[float, dict | None]:
    start = len(client.frames)
    started = time.perf_counter()
    client.send({"jsonrpc": "2.0", "id": rid, "method": method, "params": params})
    deadline = started + timeout
    reply = None
    while time.perf_counter() < deadline:
        for frame in client.frames[start:]:
            if frame.get("id") == rid:
                reply = frame
                break
        if reply is not None:
            break
        client.pump(0.005)
    return (time.perf_counter() - started) * 1000.0, reply


def measure_lsp_latency(check: bool) -> int:
    """One process, second request onward. See BEFORE_LSP_BASELINE_MS for the baseline."""
    failures: list[str] = []
    # --- 10k comment lines: index rebuild is documentSymbol after didChange.
    # The debounce is pushed out so it cannot land inside the sample.
    comment_root = Path(tempfile.mkdtemp(prefix="lsp5545-cmt-"))
    comment_path = comment_root / "comments.aura"
    comment_lines = [f"; comment line {i} ----" for i in range(10000)]
    comment_base = "\n".join(comment_lines) + "\n"
    comment_alt = "\n".join(comment_lines[:-1] + ["; comment line 9999 xxx"]) + "\n"
    (comment_root / "aura.toml").write_text("")
    comment_path.write_text(comment_base)
    comment_uri = comment_path.as_uri()
    comment_client = Client({"AURA_LSP_DEBOUNCE_MS": "60000"})
    try:
        comment_client.initialize(root=comment_root.as_uri())
        comment_client.did_open(comment_uri, comment_base)
        opened = time.perf_counter()
        while time.perf_counter() - opened < 60:
            if any(f.get("method") == "textDocument/publishDiagnostics" for f in comment_client.pump(0.05)):
                break
        comment_params = {"textDocument": {"uri": comment_uri}}
        comment_samples: list[float] = []
        current = comment_base
        for attempt in range(8):
            current = comment_alt if current == comment_base else comment_base
            comment_client.did_change(comment_uri, current, version=attempt + 2)
            elapsed, reply = timed_request(
                comment_client, 100 + attempt, "textDocument/documentSymbol", comment_params, 30
            )
            if reply is None or "result" not in reply:
                failures.append(f"comment rebuild {attempt} had no result")
                break
            comment_samples.append(elapsed)
    finally:
        comment_client.close()

    # --- 10_000 .aura files. The walk still stops at 2000 results; every
    # extra file requires main and calls anchor, so a full cap is 2000 sites.
    workspace = Path(tempfile.mkdtemp(prefix="lsp5545-ws-"))
    (workspace / "aura.toml").write_text("")
    main_path = workspace / "main.aura"
    main_text = "(define (anchor x) (+ x 1))\n"
    main_path.write_text(main_text)
    sibling = '(require "main")\n(display (anchor 1))\n'
    for index in range(10000):
        (workspace / f"f{index:05d}.aura").write_text(sibling)
    workspace_client = Client({"AURA_LSP_DEBOUNCE_MS": "60000"})
    ref_samples: list[float] = []
    ren_samples: list[float] = []
    try:
        workspace_client.initialize(root=workspace.as_uri())
        workspace_client.did_open(main_path.as_uri(), main_text)
        opened = time.perf_counter()
        while time.perf_counter() - opened < 30:
            if any(f.get("method") == "textDocument/publishDiagnostics" for f in workspace_client.pump(0.05)):
                break
        ref_params = {
            "textDocument": {"uri": main_path.as_uri()},
            "position": {"line": 0, "character": 9},
            "context": {"includeDeclaration": True},
        }
        ren_params = {
            "textDocument": {"uri": main_path.as_uri()},
            "position": {"line": 0, "character": 9},
            "newName": "anchor2",
        }
        for attempt in range(12):
            elapsed, reply = timed_request(workspace_client, 200 + attempt, "textDocument/references", ref_params, 120)
            count = len(reply.get("result", [])) if reply and "result" in reply else -1
            if count != 2000:
                failures.append(f"references {attempt} returned {count}, want 2000")
            ref_samples.append(elapsed)
        for attempt in range(12):
            elapsed, reply = timed_request(workspace_client, 400 + attempt, "textDocument/rename", ren_params, 120)
            changes = reply.get("result", {}).get("changes", {}) if reply and "result" in reply else None
            count = len(changes) if isinstance(changes, dict) else -1
            if count != 2000:
                failures.append(f"rename {attempt} edited {count} files, want 2000")
            ren_samples.append(elapsed)
    finally:
        workspace_client.close()

    def summarize(name: str, before: tuple[float, ...], after: list[float]) -> None:
        # The first request fills the caches. The gate is from the second on.
        rest = after[1:] if len(after) > 1 else after
        print(
            f"  {name}: before_p99={percentile(list(before), 99):6.1f}ms"
            f"  after_p99={percentile(rest, 99):6.1f}ms"
            f"  after_median={statistics.median(rest):6.1f}ms"
            f"  n={len(rest)}",
            flush=True,
        )

    print("#5545 baseline bcf7af598 (same harness, before the cache)", flush=True)
    if comment_samples:
        # Every sample follows a didChange, so none of them is a cache hit.
        before_comments = list(BEFORE_LSP_BASELINE_MS["comment_ms"])
        comment_median = statistics.median(comment_samples)
        print(
            f"  comment_rebuild: before_median={statistics.median(before_comments):6.1f}ms"
            f"  after_median={comment_median:6.1f}ms"
            f"  after_min={min(comment_samples):6.1f}ms after_max={max(comment_samples):6.1f}ms"
            f"  lines=10000 n={len(comment_samples)}",
            flush=True,
        )
        if check and comment_median >= 10.0:
            failures.append(f"comment index rebuild median {comment_median:.1f}ms >= 10ms")
    else:
        failures.append("comment rebuild produced no sample")
    if len(ref_samples) > 1:
        summarize("references", BEFORE_LSP_BASELINE_MS["references_ms"], ref_samples)
    else:
        failures.append("references produced no second sample")
    if len(ren_samples) > 1:
        summarize("rename", BEFORE_LSP_BASELINE_MS["rename_ms"], ren_samples)
    else:
        failures.append("rename produced no second sample")
    if check and len(ref_samples) > 1 and percentile(ref_samples[1:], 99) >= 100.0:
        failures.append(f"references p99 {percentile(ref_samples[1:], 99):.1f}ms >= 100ms")
    if check and len(ren_samples) > 1 and percentile(ren_samples[1:], 99) >= 100.0:
        failures.append(f"rename p99 {percentile(ren_samples[1:], 99):.1f}ms >= 100ms")
    for failure in failures:
        print("FAIL:", failure, file=sys.stderr)
    return 1 if failures else 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runs", type=int, default=5, help="processes per data point")
    parser.add_argument("--check", action="store_true", help="fail on the issue targets")
    parser.add_argument(
        "--issue",
        type=int,
        default=0,
        help="with --check, only enforce this issue's rows (5351, 5352, or 5545; 0 = 5351 and 5352)",
    )
    args = parser.parse_args()
    if args.issue == 5545:
        return measure_lsp_latency(args.check)

    failures: list[str] = []
    previous: dict[str, float] = {}
    for n in SIZES:
        text = gen(n)
        pos = call_site(text, n)
        row = [f"lines={text.count(chr(10)):5d}"]
        for method, name, needs_pos in REQUESTS:
            value = measure(method, text, pos if needs_pos else None, args.runs)
            row.append(f"{name}={value:6.1f}ms")
            checked = args.issue == 0 or ISSUE_OF.get(name) == args.issue
            if args.check and checked:
                if n == SIZES[-1] and value > TARGETS_MS[name]:
                    failures.append(f"{name} {value:.1f}ms > {TARGETS_MS[name]:.0f}ms at 20002 lines")
                if name in previous and value > previous[name] * 5.0:
                    failures.append(f"{name} grew {value / previous[name]:.1f}x in the last 4x lines")
            previous[name] = value
        print("  ".join(row), flush=True)

    for failure in failures:
        print("FAIL:", failure, file=sys.stderr)
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
