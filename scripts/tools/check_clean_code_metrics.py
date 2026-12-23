#!/usr/bin/env python3
"""Clean-code metrics soft gate + tracked JSON baseline (#6144).

Five metrics, reported on changed lines and summed per directory/file in
`scripts/clean_code_baseline.json`:

  1. unnamed numeric literal >= 16 or any hexadecimal literal;
  2. C/C++ function longer than 300 lines;
  3. C/C++ function with more than 8 parameters;
  4. C/C++ function nested deeper than 5 block levels;
  5. source file longer than 1500 lines.

The gate is SOFT today: it only reports (exit 0) and never changes existing
gate thresholds. The baseline is monotonic: `--update-baseline` refuses any
metric increase (raising the baseline would weaken the gate); v0.3.14 W4
(#6156) flips this gate to hard against the tracked baseline.

Whitelist (documented here and in docs/cpp-style.md):
  * literals 0/1/2; decimal literals < 16;
  * array-subscript literals (`a[1234]`);
  * test-input data lines marked `test-data` or files under tests/fixtures;
  * crypto/hash constants (FNV-1a offset/prime family) by exact value;
  * bit-width/protocol values (8/16/32/64/128) on lines carrying bit/width/
    mask/shift context;
  * constexpr/consteval/constinit/#define/enum definition lines are not
    counted as magic numbers.

The parser is lexical (comment/string aware, no clang invocation) so the gate
runs in milliseconds without third-party dependencies.
"""

from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
GIT = ["git", "-c", "safe.directory=*"]
BASELINE = ROOT / "scripts" / "clean_code_baseline.json"

SCAN_PREFIXES = ("src/", "lib/", "tests/")
CPP_EXTS = {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".ipp", ".inc", ".ixx", ".cppm"}

MAGIC_THRESHOLD = 16
FUNCTION_LINES_MAX = 300
PARAMS_MAX = 8
NESTING_MAX = 5
FILE_LINES_MAX = 1500

# Standard algorithm constants (FNV-1a offset basis / prime family).
HASH_WHITELIST = {
    0x01000193,  # 16777619 FNV-1a 32-bit prime
    0x811C9DC5,  # 2166136261 FNV-1a 32-bit offset basis
    0x100000001B3,  # 1099511628211 FNV-1a 64-bit prime
    0xCBF29CE484222325,  # 14695981039346656037 FNV-1a 64-bit offset basis
}
BIT_WIDTH_VALUES = {8, 16, 32, 64, 128}
BIT_CONTEXT_RE = re.compile(r"(?i)\b(?:bit|bits|bitwidth|width|mask|shift|uint\d+_t|int\d+_t)\b|<<|>>")
CONST_DEF_RE = re.compile(r"\b(?:constexpr|consteval|constinit)\b")
DEFINE_RE = re.compile(r"^\s*#\s*define\b")
ENUM_RE = re.compile(r"^\s*enum\b")

NUMBER_RE = re.compile(
    r"(?<![A-Za-z0-9_])(0[xX][0-9A-Fa-f']+|[0-9]+(?:\.[0-9]+)?(?:[eE][+-]?[0-9]+)?)(?:[uUlLfF]*)(?![A-Za-z0-9_])"
)
FUNC_RE = re.compile(
    r"(?m)^[ \t]*(?:(?:template\s*<[^>{}]*>\s*)?)"
    r"(?:[\w:<>,\*&~\[\]]+\s+)*?"
    r"(~?[A-Za-z_][\w]*(?:::\~?[A-Za-z_]\w*)?|operator\s*[^\s(]+)\s*\(([^;{}]*)\)\s*"
    r"(?:const\s*)?(?:noexcept(?:\s*\([^)]*\))?\s*)?(?:->\s*[^{;]+?)?\s*\{"
)
CONTROL_NAMES = {
    "if",
    "for",
    "while",
    "switch",
    "catch",
    "else",
    "do",
    "try",
    "namespace",
    "struct",
    "class",
    "enum",
    "union",
    "return",
    "sizeof",
    "alignof",
    "requires",
}


def norm(path: str) -> str:
    p = path.replace("\\", "/").strip()
    while p.startswith("./"):
        p = p[2:]
    return p.lstrip("/")


def strip_cpp(text: str) -> str:
    """Blank C/C++ comments and string/char literals, preserving newlines."""
    out: list[str] = []
    i = 0
    n = len(text)
    state = "code"
    raw_delim = ""
    while i < n:
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if state == "code":
            if c == "/" and nxt == "/":
                state = "line"
                i += 2
                out.append("  ")
                continue
            if c == "/" and nxt == "*":
                state = "block"
                i += 2
                out.append("  ")
                continue
            if c == "R" and nxt == '"':
                j = i + 2
                delim_end = text.find("(", j)
                if delim_end != -1 and delim_end - j <= 16:
                    raw_delim = text[j:delim_end]
                    out.append('"' + " " * (delim_end - i - 1))
                    state = "raw"
                    i = delim_end + 1
                    continue
            if c in ('"', "'"):
                state = "string" if c == '"' else "char"
                out.append(" ")
                i += 1
                continue
            out.append(c)
            if c == "\n":
                out.append("")  # no-op clarity
            i += 1
            continue
        if state == "line":
            if c == "\n":
                state = "code"
                out.append("\n")
            else:
                out.append(" ")
            i += 1
            continue
        if state == "block":
            if c == "*" and nxt == "/":
                state = "code"
                out.append("  ")
                i += 2
                continue
            out.append("\n" if c == "\n" else " ")
            i += 1
            continue
        if state == "raw":
            end = ")" + raw_delim + '"'
            if text.startswith(end, i):
                state = "code"
                out.append('"' + " " * (len(end) - 1))
                i += len(end)
                continue
            out.append("\n" if c == "\n" else " ")
            i += 1
            continue
        # string / char
        if c == "\\" and i + 1 < n:
            out.append("  ")
            if i + 1 < n and text[i + 1] == "\n":
                out.append("\n")
            i += 2
            continue
        if (state == "string" and c == '"') or (state == "char" and c == "'"):
            state = "code"
            out.append(" ")
            i += 1
            continue
        if c == "\n":
            state = "code"
            out.append("\n")
            i += 1
            continue
        out.append(" ")
        i += 1
    return "".join(out)


def _parse_number(token: str) -> int | None:
    core = token.rstrip("uUlLfF")
    if core.lower().startswith("0x"):
        try:
            return int(core, 16)
        except ValueError:
            return None
    try:
        return int(core)
    except ValueError:
        try:
            return int(float(core))
        except ValueError:
            return None


def _line_magic_numbers(line: str, lineno: int, rel: str, context_line: str = "") -> list[tuple[int, str]]:
    if DEFINE_RE.match(line) or CONST_DEF_RE.search(line) or ENUM_RE.match(line):
        return []
    if "test-data" in line or "// input" in line:
        return []
    if rel.startswith("tests/fixtures/"):
        return []
    out: list[tuple[int, str]] = []
    for m in NUMBER_RE.finditer(line):
        token = m.group(1)
        raw = m.group(0)
        start, end = m.start(), m.end()
        # array subscript: a[1234]
        before = line[:start].rstrip()
        after = line[end:].lstrip()
        if before.endswith("[") and after.startswith("]"):
            continue
        value = _parse_number(token)
        if value is None:
            continue
        is_hex = token.lower().startswith("0x")
        if not is_hex and value < MAGIC_THRESHOLD:
            continue
        if value in HASH_WHITELIST:
            continue
        if value in BIT_WIDTH_VALUES and BIT_CONTEXT_RE.search(f"{line} {context_line}"):
            continue
        out.append((lineno, raw))
    return out


def _count_params(params: str) -> int:
    text = params.strip()
    if not text or text == "void":
        return 0
    depth = 0
    count = 0
    has_content = False
    for ch in text:
        if ch in "([{<":
            depth += 1
            has_content = True
        elif ch in ")]}>":
            depth = max(0, depth - 1)
            has_content = True
        elif ch == "," and depth == 0:
            count += 1
            has_content = False
        else:
            if not ch.isspace():
                has_content = True
    if has_content or text:
        count += 1
    return count


def find_functions(stripped: str) -> list[dict]:
    """Lexically find C/C++ function definitions with body line spans."""
    line_starts = [0]
    for i, ch in enumerate(stripped):
        if ch == "\n":
            line_starts.append(i + 1)

    def line_of(pos: int) -> int:
        lo, hi = 0, len(line_starts) - 1
        while lo <= hi:
            mid = (lo + hi) // 2
            if line_starts[mid] <= pos:
                lo = mid + 1
            else:
                hi = mid - 1
        return hi + 1

    funcs: list[dict] = []
    seen_starts: set[int] = set()
    for m in FUNC_RE.finditer(stripped):
        name = m.group(1)
        if name in CONTROL_NAMES:
            continue
        brace = stripped.find("{", m.end() - 1)
        if brace < 0:
            continue
        if brace in seen_starts:
            continue
        # Ensure the brace belongs to this match (only whitespace between).
        if stripped[m.end() - 1 : brace].strip():
            continue
        depth = 0
        end_brace = -1
        max_depth = 0
        t = brace
        while t < len(stripped):
            ch = stripped[t]
            if ch == "{":
                depth += 1
                max_depth = max(max_depth, depth)
            elif ch == "}":
                depth -= 1
                if depth == 0:
                    end_brace = t
                    break
            t += 1
        if end_brace < 0:
            continue
        seen_starts.add(brace)
        start_line = line_of(m.start())
        end_line = line_of(end_brace)
        params = m.group(2)
        funcs.append(
            {
                "name": name,
                "start": start_line,
                "end": end_line,
                "lines": end_line - start_line + 1,
                "params": _count_params(params),
                "nesting": max_depth - 1,
            }
        )
    funcs.sort(key=lambda f: f["start"])
    return funcs


def analyze_text(rel: str, text: str) -> dict:
    """Full-file metrics used for the tracked baseline."""
    rel = norm(rel)
    suffix = Path(rel).suffix
    if suffix not in CPP_EXTS:
        return {
            "lines": len(text.splitlines()),
            "magic_numbers": 0,
            "long_functions": 0,
            "many_params": 0,
            "deep_nesting": 0,
        }
    stripped = strip_cpp(text)
    stripped_lines = stripped.splitlines()
    raw_lines = text.splitlines()
    magic = []
    for lineno, line in enumerate(stripped_lines, 1):
        raw_marker = raw_lines[lineno - 1] if lineno - 1 < len(raw_lines) else ""
        if "test-data" in raw_marker or "// input" in raw_marker:
            continue
        magic.extend(_line_magic_numbers(line, lineno, rel, raw_marker))
    funcs = find_functions(stripped)
    return {
        "lines": len(text.splitlines()),
        "magic_numbers": len(magic),
        "long_functions": sum(1 for f in funcs if f["lines"] > FUNCTION_LINES_MAX),
        "many_params": sum(1 for f in funcs if f["params"] > PARAMS_MAX),
        "deep_nesting": sum(1 for f in funcs if f["nesting"] > NESTING_MAX),
    }


def analyze_changed(rel: str, text: str, changed: set[int] | None) -> list[dict]:
    """Report threshold violations intersecting *changed* lines (None = all)."""
    rel = norm(rel)
    if Path(rel).suffix not in CPP_EXTS:
        return []
    stripped = strip_cpp(text)
    stripped_lines = stripped.splitlines()
    raw_lines = text.splitlines()
    findings: list[dict] = []

    def is_changed(lo: int, hi: int | None = None) -> bool:
        if changed is None:
            return True
        if hi is None:
            hi = lo
        return any(n in changed for n in range(lo, hi + 1))

    if len(raw_lines) > FILE_LINES_MAX and is_changed(1, len(raw_lines)):
        findings.append(
            {
                "metric": "large_files",
                "path": rel,
                "line": 1,
                "value": len(raw_lines),
                "message": f"file {len(raw_lines)} lines > {FILE_LINES_MAX}",
            }
        )

    for lineno, line in enumerate(stripped_lines, 1):
        if changed is not None and lineno not in changed:
            continue
        raw_marker = raw_lines[lineno - 1] if lineno - 1 < len(raw_lines) else ""
        if "test-data" in raw_marker or "// input" in raw_marker:
            continue
        for _, raw in _line_magic_numbers(line, lineno, rel, raw_marker):
            findings.append(
                {
                    "metric": "magic_numbers",
                    "path": rel,
                    "line": lineno,
                    "value": raw,
                    "message": f"unnamed magic number {raw}",
                }
            )

    for fn in find_functions(stripped):
        if not is_changed(fn["start"], fn["end"]):
            continue
        if fn["lines"] > FUNCTION_LINES_MAX:
            findings.append(
                {
                    "metric": "long_functions",
                    "path": rel,
                    "line": fn["start"],
                    "value": fn["lines"],
                    "message": f"function {fn['name']} {fn['lines']} lines > {FUNCTION_LINES_MAX}",
                }
            )
        if fn["params"] > PARAMS_MAX:
            findings.append(
                {
                    "metric": "many_params",
                    "path": rel,
                    "line": fn["start"],
                    "value": fn["params"],
                    "message": f"function {fn['name']} has {fn['params']} params > {PARAMS_MAX}",
                }
            )
        if fn["nesting"] > NESTING_MAX:
            findings.append(
                {
                    "metric": "deep_nesting",
                    "path": rel,
                    "line": fn["start"],
                    "value": fn["nesting"],
                    "message": f"function {fn['name']} nests {fn['nesting']} > {NESTING_MAX}",
                }
            )
    return findings


def _git(args: list[str]) -> str | None:
    try:
        proc = subprocess.run([*GIT, *args], cwd=ROOT, capture_output=True, text=True, check=False)
    except FileNotFoundError:
        return None
    return proc.stdout if proc.returncode == 0 else None


def _ref_exists(ref: str) -> bool:
    proc = subprocess.run([*GIT, "rev-parse", "--verify", "--quiet", ref], cwd=ROOT, capture_output=True, check=False)
    return proc.returncode == 0


def _parse_diff_added(diff: str) -> dict[str, set[int]]:
    out: dict[str, set[int]] = {}
    cur: str | None = None
    hunk_re = re.compile(r"^@@ -\d+(?:,\d+)? \+(\d+)(?:,(\d+))? @@")
    for line in diff.splitlines():
        if line.startswith("+++ "):
            p = line[4:].strip()
            cur = norm(p[2:]) if p.startswith("b/") else None
            continue
        m = hunk_re.match(line)
        if m and cur:
            start = int(m.group(1))
            count = int(m.group(2) or "1")
            if count > 0:
                out.setdefault(cur, set()).update(range(start, start + count))
    return out


def collect_changed_lines(mode: str = "gate") -> dict[str, set[int] | None]:
    changed: dict[str, set[int]] = {}
    args0 = ["diff", "--unified=0", "--no-color", "--find-renames"]
    if mode == "cached":
        out = _git([*args0, "--cached"])
        if out is None:
            raise RuntimeError("git diff --cached failed")
        return dict(_parse_diff_added(out))
    base = next((ref for ref in ("origin/main", "main", "HEAD") if _ref_exists(ref)), None)
    if base is None:
        raise RuntimeError("no base ref")
    committed = _git([*args0, f"{base}...HEAD"])
    if committed is None:
        committed = _git([*args0, base, "HEAD"])
    if committed is None:
        raise RuntimeError("git diff failed")
    for out in (
        committed,
        _git([*args0, "--cached"]) or "",
        _git([*args0]) or "",
    ):
        for path, lines in _parse_diff_added(out).items():
            changed.setdefault(path, set()).update(lines)
    untracked = _git(["ls-files", "--others", "--exclude-standard"]) or ""
    result: dict[str, set[int] | None] = dict(changed)
    for rel in (norm(x) for x in untracked.splitlines()):
        if rel:
            result[rel] = None
    return result


def _scoped_files() -> list[Path]:
    files: list[Path] = []
    for prefix in SCAN_PREFIXES:
        base = ROOT / prefix.rstrip("/")
        if not base.is_dir():
            continue
        for p in sorted(base.rglob("*")):
            if p.is_file() and p.suffix in CPP_EXTS:
                rel = str(p.relative_to(ROOT))
                if rel.startswith("tests/fixtures/"):
                    continue
                files.append(p)
    return files


def compute_baseline() -> dict:
    files: dict[str, dict] = {}
    dirs: dict[str, dict] = {}
    totals = {
        "magic_numbers": 0,
        "long_functions": 0,
        "many_params": 0,
        "deep_nesting": 0,
        "large_files": 0,
    }
    keys = ("magic_numbers", "long_functions", "many_params", "deep_nesting")
    for path in _scoped_files():
        rel = str(path.relative_to(ROOT))
        try:
            text = path.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        m = analyze_text(rel, text)
        entry = {k: int(m[k]) for k in keys}
        entry["lines"] = int(m["lines"])
        large = 1 if m["lines"] > FILE_LINES_MAX else 0
        entry["large_files"] = large
        if any(entry[k] for k in (*keys, "large_files")):
            files[rel] = entry
        parts = rel.split("/")
        d = "/".join(parts[:2]) if len(parts) > 2 else parts[0]
        agg = dirs.setdefault(
            d,
            {
                "files": 0,
                "lines": 0,
                "magic_numbers": 0,
                "long_functions": 0,
                "many_params": 0,
                "deep_nesting": 0,
                "large_files": 0,
            },
        )
        agg["files"] += 1
        agg["lines"] += entry["lines"]
        for k in ("magic_numbers", "long_functions", "many_params", "deep_nesting", "large_files"):
            agg[k] += entry[k]
            totals[k] += entry[k]
    return {
        "schema_version": 1,
        "description": "v0.3.14 W0 (#6144) clean-code metrics baseline; monotonic (only decreases allowed).",
        "rules": {
            "magic_number_min": MAGIC_THRESHOLD,
            "function_lines_max": FUNCTION_LINES_MAX,
            "params_max": PARAMS_MAX,
            "nesting_max": NESTING_MAX,
            "file_lines_max": FILE_LINES_MAX,
        },
        "whitelist": "0/1/2, decimals <16, array subscripts, test-data lines, FNV hash constants, "
        "bit-width/protocol values with bit context, constexpr/#define/enum lines.",
        "totals": totals,
        "directories": dict(sorted(dirs.items())),
        "files": dict(sorted(files.items())),
    }


def compare_baseline(old: dict, new: dict) -> list[str]:
    """Return increases (old -> new) that would raise (weaken) the baseline."""
    regressions: list[str] = []
    for scope in ("totals", "directories", "files"):
        old_scope = old.get(scope, {})
        new_scope = new.get(scope, {})
        if scope == "totals":
            pairs = [(("totals",), old_scope, new_scope)]
        else:
            pairs = []
            for key in sorted(set(old_scope) | set(new_scope)):
                pairs.append(((scope, key), old_scope.get(key, {}), new_scope.get(key, {})))
        for label, ov, nv in pairs:
            # `lines` is informational context (helper/header growth is not a
            # quality regression); the monotonic ratchet covers the five
            # rule metrics only.
            for metric in (
                "magic_numbers",
                "long_functions",
                "many_params",
                "deep_nesting",
                "large_files",
            ):
                o = int(ov.get(metric, 0)) if isinstance(ov, dict) else 0
                n = int(nv.get(metric, 0)) if isinstance(nv, dict) else 0
                if n > o:
                    regressions.append(f"{'/'.join(label)}.{metric}: {o} -> {n}")
    return regressions


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--cached", action="store_true", help="staged changes only")
    ap.add_argument("--soft", action="store_true", help="force soft mode (default)")
    ap.add_argument("--strict", action="store_true", help="exit 1 when findings are reported")
    ap.add_argument("--update-baseline", action="store_true", help="rewrite baseline; increases are refused")
    ap.add_argument("--baseline", type=Path, default=BASELINE, help="baseline JSON path")
    args = ap.parse_args(argv)

    if args.update_baseline:
        new = compute_baseline()
        if args.baseline.is_file():
            old = json.loads(args.baseline.read_text(encoding="utf-8"))
            regressions = compare_baseline(old, new)
            if regressions:
                print("refusing to raise clean-code baseline (monotonic only):", file=sys.stderr)
                for r in regressions[:40]:
                    print(f"  {r}", file=sys.stderr)
                return 1
        args.baseline.write_text(json.dumps(new, indent=2) + "\n", encoding="utf-8")
        t = new["totals"]
        print(
            "clean-code baseline written: "
            f"magic={t['magic_numbers']} long_funcs={t['long_functions']} "
            f"many_params={t['many_params']} deep_nesting={t['deep_nesting']} "
            f"large_files={t['large_files']}"
        )
        return 0

    mode = "cached" if args.cached else "gate"
    try:
        paths = collect_changed_lines(mode)
    except RuntimeError as exc:
        print(f"clean-code metrics: {exc}; skipping (soft)", file=sys.stderr)
        return 0
    findings: list[dict] = []
    for rel, lines in sorted(paths.items()):
        rel = norm(rel)
        if not rel.startswith(SCAN_PREFIXES) or Path(rel).suffix not in CPP_EXTS:
            continue
        if rel.startswith("tests/fixtures/"):
            continue
        p = ROOT / rel
        if not p.is_file():
            continue
        try:
            text = p.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        findings.extend(analyze_changed(rel, text, lines))

    baseline_warn: list[str] = []
    if args.baseline.is_file():
        base = json.loads(args.baseline.read_text(encoding="utf-8"))
        totals = base.get("totals", {})
        if totals:
            print(
                "clean-code metrics baseline: "
                f"magic={totals.get('magic_numbers', 0)} long_funcs={totals.get('long_functions', 0)} "
                f"many_params={totals.get('many_params', 0)} deep_nesting={totals.get('deep_nesting', 0)} "
                f"large_files={totals.get('large_files', 0)}"
            )

    if findings:
        print(f"clean-code soft gate: {len(findings)} changed-line finding(s)")
        for f in findings[:200]:
            print(f"  {f['path']}:{f['line']}: {f['metric']}: {f['message']}")
        if len(findings) > 200:
            print(f"  ... and {len(findings) - 200} more")
    else:
        print("clean-code soft gate: no changed-line findings")
    for w in baseline_warn:
        print(w, file=sys.stderr)

    if args.strict and findings:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
