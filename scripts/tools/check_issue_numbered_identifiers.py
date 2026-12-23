#!/usr/bin/env python3
"""Reject newly introduced issue-numbered identifiers on changed lines.

Part of v0.3.14 W0 (#6143). Unlike check_new_test_files.py (path names only),
this gate inspects added/modified lines and blocks new identifiers carrying a
standalone 3-4 digit issue token (`foo_6122`, `g_2310_force`, `AURA_CAP`,
`test_4855_case`). Coverage:

  * C/C++ identifiers (functions, variables, members, macros, namespaces) in
    .c/.cc/.cpp/.cxx/.h/.hh/.hpp/.ipp/.inc/.ixx/.cppm, with comments and string
    literals ignored;
  * CTest names in `add_test(NAME ...)` and CMake `function(...)`/`macro(...)`;
  * Python identifiers (all NAME tokens, including `def test_*`), with
    comments and strings ignored;
  * Aura definition names under lib/ and tests/suite, plus `(test-file "...")`
    paths; `(hash "issue" N)` metadata is never touched.

Only lines added/modified versus origin/main (plus staged, unstaged and
untracked files in gate mode; staged only with --cached) are checked, so the
historical backlog does not block unrelated edits. Provenance belongs in
comments, commit messages or `(hash "issue" N)` metadata.

Whitelist: the only numeric names allowed are genuinely standard / protocol /
algorithm constants. Each entry needs a written reason below. There is no
wildcard exemption.
"""

from __future__ import annotations

import argparse
import re
import subprocess
import sys
import tokenize
from io import StringIO
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
GIT = ["git", "-c", "safe.directory=*"]

# Exact identifier whitelist: name -> reason. Keep this list short and
# justified; issue-numbered production/test names are never whitelisted.
IDENTIFIER_WHITELIST: dict[str, str] = {
    "fe_reduce_256": "field-element reduction width from the stdlib/RFC algorithm contract",
    "steal_score_bucket_100_149": "scheduler score bucket boundary range, not an issue id",
    "SRFI-113": "SRFI standard number (set library)",
    "SRFI-125": "SRFI standard number (intermediate hash tables)",
    "SRFI-125:": "SRFI standard number with trailing punctuation",
    "SRFI-128": "SRFI standard number (comparators)",
    "SRFI-132": "SRFI standard number (sorting)",
    "SRFI-133": "SRFI standard number (vectors)",
    "SRFI-151": "SRFI standard number (bitwise operations)",
    "SRFI-151:": "SRFI standard number with trailing punctuation",
    "arXiv:1811": "arXiv paper identifier prefix",
    "arXiv:2509": "arXiv paper identifier prefix",
    "arXiv:2510": "arXiv paper identifier prefix",
    "K-EXC-5118": "Aura exception reason code",
    "B-uuid-2026-07-18-A": "UUID fixture format variant",
    "docs-archive-pre-2026-06": "historical docs archive date label",
}

CPP_EXTS = {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".ipp", ".inc", ".ixx", ".cppm"}
PY_EXTS = {".py"}
AURA_EXTS = {".aura"}
CMAKE_NAMES = {"CMakeLists.txt"}
SCAN_PREFIXES = ("src/", "lib/", "tests/", "scripts/", "cmake/", "tools/", ".github/")

IDENT_RE = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")
ISSUE_TOKEN_RE = re.compile(r"(?:^|_)issue_?[0-9]{3,4}(?:_|$)|(?:^|_)[0-9]{3,4}(?:_|$)")
AURA_WORD_RE = re.compile(r"[A-Za-z_][A-Za-z0-9_:?!*+\-/]*")
AURA_DEFINE_RE = re.compile(r"\(\s*(?:export\s+)?(?:define|define-syntax)\s+\(?\s*([^\s()\[\]{}]+)")
AURA_TEST_FILE_RE = re.compile(r"\(\s*test-file\s+\"([^\"]+)\"")
CMAKE_TEST_RE = re.compile(r"add_test\s*\(\s*NAME\s+([^\s)]+)", re.IGNORECASE)
CMAKE_FUNC_RE = re.compile(r"(?:function|macro)\s*\(\s*([A-Za-z_][A-Za-z0-9_]*)", re.IGNORECASE)
PATH_ISSUE_RE = re.compile(r"(?<![A-Za-z0-9])[0-9]{3,5}(?![A-Za-z0-9])")


def norm(path: str) -> str:
    p = path.replace("\\", "/").strip()
    while p.startswith("./"):
        p = p[2:]
    return p.lstrip("/")


def has_issue_number(name: str) -> bool:
    """True when *name* carries an issue-number token (3-4 digits) or issue_ prefix."""
    if name in IDENTIFIER_WHITELIST:
        return False
    # Aura names may contain ':' / '-' / '?'; inspect alphanumeric segments.
    return any(re.fullmatch(r"[0-9]{3,4}", seg) for seg in re.split(r"[^A-Za-z0-9]+", name))


def _strip_cpp(text: str) -> list[str]:
    """Return source lines with comments and string/char literals blanked."""
    out: list[str] = []
    i = 0
    n = len(text)
    line: list[str] = []
    state = "code"
    raw_delim = ""
    while i < n:
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if state == "code":
            if c == "/" and nxt == "/":
                state = "line_comment"
                i += 2
                continue
            if c == "/" and nxt == "*":
                state = "block_comment"
                i += 2
                continue
            if c == "R" and nxt == '"':
                j = i + 2
                delim_end = text.find("(", j)
                if delim_end != -1 and delim_end - j <= 16:
                    raw_delim = text[j:delim_end]
                    state = "raw"
                    i = delim_end + 1
                    continue
            if c == '"':
                state = "string"
                line.append(" ")
                i += 1
                continue
            if c == "'":
                state = "char"
                line.append(" ")
                i += 1
                continue
            line.append(c)
            if c == "\n":
                out.append("".join(line))
                line = []
            i += 1
            continue
        if state == "line_comment":
            if c == "\n":
                state = "code"
                out.append("".join(line))
                line = []
            i += 1
            continue
        if state == "block_comment":
            if c == "*" and nxt == "/":
                state = "code"
                i += 2
                continue
            if c == "\n":
                out.append("".join(line))
                line = []
            i += 1
            continue
        if state == "raw":
            end = ")" + raw_delim + '"'
            if text.startswith(end, i):
                state = "code"
                i += len(end)
                continue
            if c == "\n":
                out.append("".join(line))
                line = []
            i += 1
            continue
        if state in ("string", "char"):
            if c == "\\" and i + 1 < n:
                i += 2
                continue
            if (state == "string" and c == '"') or (state == "char" and c == "'"):
                state = "code"
            if c == "\n":
                state = "code"
                out.append("".join(line))
                line = []
            i += 1
            continue
    if line:
        out.append("".join(line))
    return out


def _strip_c_comments_only(text: str) -> list[str]:
    """Strip /* */ and // comments but keep string contents (for CMake/CTest/Aura)."""
    out: list[str] = []
    i = 0
    n = len(text)
    line: list[str] = []
    state = "code"
    while i < n:
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if state == "code":
            if c == "/" and nxt == "/":
                state = "line"
                i += 2
                continue
            if c == "/" and nxt == "*":
                state = "block"
                i += 2
                continue
            line.append(c)
            if c == "\n":
                out.append("".join(line))
                line = []
            i += 1
            continue
        if state == "line":
            if c == "\n":
                state = "code"
                out.append("".join(line))
                line = []
            i += 1
            continue
        if state == "block":
            if c == "*" and nxt == "/":
                state = "code"
                i += 2
                continue
            if c == "\n":
                out.append("".join(line))
                line = []
            i += 1
            continue
    if line:
        out.append("".join(line))
    return out


def _strip_aura(text: str) -> tuple[list[str], list[tuple[int, str]]]:
    """Return (code lines with comments/strings blanked, test-file paths with line no)."""
    lines_out: list[str] = []
    test_files: list[tuple[int, str]] = []
    for lineno, raw in enumerate(text.splitlines(), 1):
        # Block comments are written (comment ...) in Aura; line comments use ';'.
        line_chars: list[str] = []
        i = 0
        in_string = False
        while i < len(raw):
            c = raw[i]
            if in_string:
                if c == "\\" and i + 1 < len(raw):
                    i += 2
                    continue
                if c == '"':
                    in_string = False
                    line_chars.append(" ")
                i += 1
                continue
            if c == ";":
                break
            if c == '"':
                in_string = True
                line_chars.append(" ")
                i += 1
                continue
            line_chars.append(c)
            i += 1
        code = "".join(line_chars)
        m = AURA_TEST_FILE_RE.search(raw)
        if m:
            test_files.append((lineno, m.group(1)))
        lines_out.append(code)
    return lines_out, test_files


def scan_text(rel: str, text: str, changed: set[int] | None = None) -> list[tuple[int, str]]:
    """Return (line, identifier) findings in *text*.

    *changed* None means every line is considered changed (used for untracked
    files). Otherwise only 1-based line numbers in *changed* are reported.
    """
    rel = norm(rel)
    suffix = Path(rel).suffix
    findings: list[tuple[int, str]] = []
    seen: set[tuple[int, str]] = set()

    def add(line_no: int, name: str) -> None:
        if changed is not None and line_no not in changed:
            return
        if not has_issue_number(name):
            return
        key = (line_no, name)
        if key not in seen:
            seen.add(key)
            findings.append(key)

    if suffix in CPP_EXTS:
        for lineno, line in enumerate(_strip_cpp(text), 1):
            if changed is not None and lineno not in changed:
                continue
            for m in IDENT_RE.finditer(line):
                add(lineno, m.group(0))
        return findings

    if suffix in PY_EXTS:
        try:
            tokens = tokenize.generate_tokens(StringIO(text).readline)
            for tok in tokens:
                if tok.type == tokenize.NAME:
                    add(tok.start[0], tok.string)
        except (tokenize.TokenError, IndentationError, SyntaxError):
            # Fallback: blank comments/strings approximately, scan names.
            for lineno, line in enumerate(text.splitlines(), 1):
                for m in IDENT_RE.finditer(line.split("#", 1)[0]):
                    add(lineno, m.group(0))
        return findings

    if suffix in AURA_EXTS:
        lines, test_files = _strip_aura(text)
        for lineno, line in enumerate(lines, 1):
            if changed is not None and lineno not in changed:
                continue
            for m in AURA_DEFINE_RE.finditer(line):
                name = m.group(1)
                for word in AURA_WORD_RE.findall(name):
                    add(lineno, word)
            for word in AURA_WORD_RE.findall(line):
                add(lineno, word)
        for lineno, path in test_files:
            if changed is not None and lineno not in changed:
                continue
            if any(PATH_ISSUE_RE.search(part) for part in path.replace("\\", "/").split("/")):
                add(lineno, f"(test-file {path})")
        return findings

    if Path(rel).name in CMAKE_NAMES or suffix == ".cmake":
        for lineno, line in enumerate(_strip_c_comments_only(text), 1):
            if changed is not None and lineno not in changed:
                continue
            for m in CMAKE_TEST_RE.finditer(line):
                add(lineno, m.group(1))
            for m in CMAKE_FUNC_RE.finditer(line):
                add(lineno, m.group(1))
        return findings

    return findings


def _git(args: list[str]) -> str | None:
    try:
        proc = subprocess.run([*GIT, *args], cwd=ROOT, capture_output=True, text=True, check=False)
    except FileNotFoundError:
        return None
    if proc.returncode != 0:
        return None
    return proc.stdout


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
            if p.startswith("b/"):
                cur = norm(p[2:])
            elif p == "/dev/null":
                cur = None
            else:
                cur = None
            continue
        if line.startswith("--- "):
            continue
        m = hunk_re.match(line)
        if m and cur:
            start = int(m.group(1))
            count = int(m.group(2) or "1")
            if count > 0:
                out.setdefault(cur, set()).update(range(start, start + count))
    return out


def _merge(dst: dict[str, set[int]], src: dict[str, set[int]]) -> None:
    for path, lines in src.items():
        dst.setdefault(path, set()).update(lines)


def collect_changed_lines(mode: str = "gate") -> dict[str, set[int] | None]:
    """Changed lines per path. None means the whole untracked file is new."""
    changed: dict[str, set[int]] = {}
    add_args = ["diff", "--unified=0", "--no-color", "--find-renames"]
    if mode == "cached":
        out = _git([*add_args, "--cached"])
        if out is None:
            raise RuntimeError("git diff --cached failed; refusing to skip identifier check")
        _merge(changed, _parse_diff_added(out))
        return dict(changed)

    base = next((ref for ref in ("origin/main", "main", "HEAD") if _ref_exists(ref)), None)
    if base is None:
        raise RuntimeError("git has no origin/main, main, or HEAD; refusing to skip identifier check")
    committed = _git([*add_args, f"{base}...HEAD"])
    if committed is None:
        committed = _git([*add_args, base, "HEAD"])
    if committed is None:
        raise RuntimeError(f"git diff against {base} failed; refusing to skip identifier check")
    _merge(changed, _parse_diff_added(committed))
    staged = _git([*add_args, "--cached"])
    unstaged = _git([*add_args])
    if staged is None or unstaged is None:
        raise RuntimeError("git could not diff staged/unstaged changes; refusing to skip identifier check")
    _merge(changed, _parse_diff_added(staged))
    _merge(changed, _parse_diff_added(unstaged))
    untracked = _git(["ls-files", "--others", "--exclude-standard"])
    if untracked is None:
        raise RuntimeError("git could not list untracked files; refusing to skip identifier check")
    result: dict[str, set[int] | None] = dict(changed)
    for rel in (norm(x) for x in untracked.splitlines()):
        if rel:
            result[rel] = None
    return result


def _is_scoped(path: str) -> bool:
    return path.startswith(SCAN_PREFIXES) or Path(path).name in CMAKE_NAMES or path.endswith(".cmake")


def scan_worktree(paths: dict[str, set[int] | None] | None = None) -> list[tuple[str, int, str]]:
    if paths is None:
        paths = collect_changed_lines("gate")
    findings: list[tuple[str, int, str]] = []
    for rel, lines in sorted(paths.items()):
        rel = norm(rel)
        if not _is_scoped(rel):
            continue
        p = ROOT / rel
        if not p.is_file():
            continue
        suffix = p.suffix
        if suffix not in CPP_EXTS | PY_EXTS | AURA_EXTS and Path(rel).name not in CMAKE_NAMES and suffix != ".cmake":
            continue
        try:
            text = p.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        line_filter = lines if lines is not None else None
        for lineno, name in scan_text(rel, text, line_filter):
            findings.append((rel, lineno, name))
    return findings


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--cached", action="store_true", help="staged changes only (pre-commit)")
    args = ap.parse_args(argv)
    mode = "cached" if args.cached else "gate"
    try:
        paths = collect_changed_lines(mode)
        findings = scan_worktree(paths)
    except RuntimeError as exc:
        print(f"issue-identifier check failed open: {exc}", file=sys.stderr)
        return 1
    if not findings:
        return 0
    print("new issue-numbered identifier(s) blocked by docs/naming_convention.md:", file=sys.stderr)
    for rel, lineno, name in findings:
        print(f"  {rel}:{lineno}: {name}", file=sys.stderr)
    print(
        'Rename to a domain name; keep provenance in comments or (hash "issue" N).',
        file=sys.stderr,
    )
    return 1


if __name__ == "__main__":
    sys.exit(main())
