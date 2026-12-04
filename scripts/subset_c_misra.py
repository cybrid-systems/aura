#!/usr/bin/env python3
"""MISRA C rule-subset gate for `aura --emit-c --no-runtime` output (#5628).

Checks generated `.c`/`.h` files against the MISRA C:2012 (Amendment 2 /
2023 numbering) rules listed in RULES, which docs/subset-c.md#misra
explains. A rule is either scanned here (on the comment- and string-free
text, plus the `.map.json` call graph for Rule 17.2) or handed to the C
compiler as a warning that -Werror turns into a failure (COMPILER_FLAGS).

Every finding must be covered by an entry in the deviation record
(docs/subset-c-misra-deviations.json by default): rule, scope, reason and a
review verdict. A finding no entry covers fails the gate, so does an entry
without a reason or verdict. This is a project checker, not a MISRA
compliance tool: it does not claim the full rule set or certification.

Usage:
  python3 scripts/subset_c_misra.py OUT.c [OUT2.c ...] [--deviations FILE]
      [--cc CC] [--no-compile] [--json]
Exit status: 0 clean (all findings deviated), 1 undocumented finding or bad
deviation record, 2 usage error.
"""

from __future__ import annotations

import argparse
import fnmatch
import json
import re
import shutil
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_DEVIATIONS = ROOT / "docs" / "subset-c-misra-deviations.json"
if not DEFAULT_DEVIATIONS.is_file():
    # an installed bundle (#5768): share/subset-c/ holds the script and the record
    DEFAULT_DEVIATIONS = Path(__file__).resolve().with_name("subset-c-misra-deviations.json")

# rule -> (category, title); scanned by this script
RULES = {
    "Dir 4.6": ("advisory", "typedefs that indicate size and signedness instead of basic numerical types"),
    "R11.5": ("advisory", "conversion from pointer to void into pointer to object"),
    "R15.1": ("advisory", "goto shall not be used"),
    "R15.6": ("required", "bodies of if/else/for/while/do shall be compound statements"),
    "R16.x": ("required", "switch statements (the generator emits none; any switch is reported)"),
    "R17.1": ("required", "the features of <stdarg.h> shall not be used"),
    "R17.2": ("required", "functions shall not call themselves, directly or indirectly"),
    "R18.8": ("required", "variable-length array types shall not be used"),
    "R19.2": ("advisory", "the union keyword should not be used"),
    "R20.1": ("advisory", "#include directives only preceded by preprocessor directives or comments"),
    "R20.5": ("advisory", "#undef should not be used"),
    "R20.10": ("advisory", "the # and ## preprocessor operators should not be used"),
    "R21.2": ("required", "a reserved identifier or macro name shall not be declared"),
    "R21.3": ("required", "memory allocation functions of <stdlib.h> shall not be used"),
    "R21.4": ("required", "<setjmp.h> shall not be used"),
    "R21.5": ("required", "<signal.h> shall not be used"),
    "R21.6": ("required", "standard library input/output functions shall not be used"),
    "R21.8": ("required", "abort, exit, getenv and system of <stdlib.h> shall not be used"),
    "R21.10": ("required", "standard library time and date functions shall not be used"),
}

# Rules delegated to the compiler (-Werror makes each a failure).
COMPILER_FLAGS = {
    "R1.1/R1.2": ["-std=c17", "-pedantic-errors"],
    "R10.3/R10.4/R10.8": ["-Wconversion", "-Wsign-conversion", "-Wfloat-conversion"],
    "R5.3": ["-Wshadow"],
    "R8.2": ["-Wstrict-prototypes", "-Wold-style-definition"],
    "R8.4": ["-Wmissing-prototypes"],
    "R11.8": ["-Wcast-qual"],
    "R18.8": ["-Wvla"],
    "R20.9": ["-Wundef"],
    "R17.7": ["-Wunused-result"],
    "R2.x": ["-Wunused", "-Wunused-parameter"],
    # R11.5 implicit void * -> object pointer (gcc: -Wc++-compat; clang:
    # -Wimplicit-void-ptr-cast, which clang groups under -Wc++-compat) #5769
    "R11.5": ["-Wc++-compat"],
    "general": ["-Wall", "-Wextra", "-Werror"],
}

C11_RESERVED_OK = {"_Bool", "_Alignas", "_Alignof", "_Static_assert", "_Noreturn", "_Thread_local", "__cplusplus"}
BASIC_TYPES = re.compile(r"\b(?:(?:signed|unsigned)\s+)?(?:int|long|short|char)\b|\b(?:signed|unsigned)\b")
STDIO_FUNCS = re.compile(
    r"\b(?:printf|fprintf|sprintf|snprintf|puts|fputs|putchar|getchar|fopen|fclose|fread|fwrite|scanf|fscanf|sscanf|perror)\s*\("
)
ALLOC_FUNCS = re.compile(r"\b(?:malloc|calloc|realloc|free|aligned_alloc)\s*\(")
TERM_FUNCS = re.compile(r"\b(?:abort|exit|_Exit|quick_exit|getenv|system)\s*\(")
TIME_FUNCS = re.compile(r"\b(?:time|clock|difftime|mktime|localtime|gmtime|strftime)\s*\(")
FUNC_DEF = re.compile(
    r"^(?:static\s+)?(?:inline\s+)?(?:AURA_SUB_NORETURN\s+)?[A-Za-z_][\w \t\*]*?\b([A-Za-z_]\w*)\s*\(([^;{}]*)\)\s*\{",
    re.M,
)


@dataclass(frozen=True)
class Finding:
    rule: str
    file: str
    line: int
    function: str
    text: str

    def as_dict(self) -> dict[str, object]:
        return {"rule": self.rule, "file": self.file, "line": self.line, "function": self.function, "text": self.text}


def strip_comments_and_strings(src: str) -> str:
    """Blank comments and string/char literals, keeping newlines and columns."""
    out = []
    i, n = 0, len(src)
    while i < n:
        c = src[i]
        if src.startswith("/*", i):
            j = src.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append(re.sub(r"[^\n]", " ", src[i:j]))
            i = j
        elif src.startswith("//", i):
            j = src.find("\n", i)
            j = n if j < 0 else j
            out.append(" " * (j - i))
            i = j
        elif c in "\"'":
            j = i + 1
            while j < n and src[j] != c:
                j += 2 if src[j] == "\\" else 1
            j = min(j + 1, n)
            out.append(c + " " * (j - i - 2) + c if j - i >= 2 else src[i:j])
            i = j
        else:
            out.append(c)
            i += 1
    return "".join(out)


def function_spans(code: str) -> list[tuple[str, int, int, str]]:
    """(name, body_start, body_end, params) for each function definition."""
    # blank #line (kept length) between a signature and its body
    code = re.sub(r"(?m)^[ \t]*#.*$", lambda m: " " * len(m.group(0)), code)
    spans = []
    for m in FUNC_DEF.finditer(code):
        name = m.group(1)
        if name in {"if", "for", "while", "switch", "return", "sizeof"}:
            continue
        start = m.end() - 1
        depth = 0
        for k in range(start, len(code)):
            if code[k] == "{":
                depth += 1
            elif code[k] == "}":
                depth -= 1
                if depth == 0:
                    spans.append((name, start, k + 1, m.group(2)))
                    break
    return spans


def function_at(spans: list[tuple[str, int, int, str]], offset: int) -> str:
    for name, s, e, _ in spans:
        if s <= offset < e:
            return name
    return ""


def scan_text(path: Path, code: str) -> list[Finding]:
    findings: list[Finding] = []
    spans = function_spans(code)
    lines = code.splitlines()
    seen_code = False

    def add(rule: str, lineno: int, text: str) -> None:
        offset = sum(len(x) + 1 for x in lines[: lineno - 1])
        findings.append(Finding(rule, str(path), lineno, function_at(spans, offset), text.strip()[:160]))

    # names declared void * anywhere in the file (parameters and locals)
    void_ptrs = set(re.findall(r"\bvoid\s*\*\s*(?:const\s+)?([A-Za-z_]\w*)\b(?!\s*\()", code))
    for no, raw in enumerate(lines, 1):
        line = raw.strip()
        if not line:
            continue
        if line.startswith("#"):
            directive = line[1:].strip()
            if directive.startswith("include"):
                if seen_code:
                    add("R20.1", no, raw)
                hdr = directive[len("include") :].strip()
                for rule, names in (
                    ("R21.4", ("<setjmp.h>",)),
                    ("R21.5", ("<signal.h>",)),
                    ("R21.6", ("<stdio.h>", "<wchar.h>")),
                    ("R21.10", ("<time.h>",)),
                    ("R17.1", ("<stdarg.h>",)),
                ):
                    if hdr in names:
                        add(rule, no, raw)
            elif directive.startswith("undef"):
                add("R20.5", no, raw)
            elif directive.startswith("define") and re.search(r"[^#]#[^#]|##", directive[6:]):
                add("R20.10", no, raw)
            continue
        if line not in {"{", "}"} and not line.startswith(('extern "C"', "}")):
            seen_code = True
        if re.search(r"\bgoto\b", line):
            add("R15.1", no, raw)
        if re.search(r"\bswitch\s*\(", line):
            add("R16.x", no, raw)
        if re.search(r"\bunion\b", line):
            add("R19.2", no, raw)
        if re.search(r"\bva_(?:start|arg|end|copy|list)\b", line):
            add("R17.1", no, raw)
        if ALLOC_FUNCS.search(line):
            add("R21.3", no, raw)
        if STDIO_FUNCS.search(line):
            add("R21.6", no, raw)
        if TERM_FUNCS.search(line):
            add("R21.8", no, raw)
        if TIME_FUNCS.search(line):
            add("R21.10", no, raw)
        for ident in re.findall(r"\b(_[A-Z_]\w*|\w*__\w*)\b", line):
            if ident not in C11_RESERVED_OK:
                add("R21.2", no, f"{ident}: {line}")
        stripped_uc = re.sub(r"\bunsigned\s+char\b", "", line)
        if BASIC_TYPES.search(stripped_uc):
            add("Dir 4.6", no, raw)
        if re.search(r"\(\s*[A-Za-z_]\w*(?:\s+const)?\s*\*\s*\)\s*aura_sub_alloc\s*\(", line):
            add("R11.5", no, raw)
        else:
            # #5769: any other void * -> object pointer conversion, explicit
            # ((T *)p) or implicit (T *q = p; q = p;), where p is declared void *
            for m in re.finditer(
                r"\(\s*(?:const\s+)?([A-Za-z_]\w*)(?:\s+const)?\s*\*\s*\)\s*\(?\s*([A-Za-z_]\w*)", line
            ):
                if m.group(1) != "void" and m.group(2) in void_ptrs:
                    add("R11.5", no, raw)
                    break
            else:
                m = re.search(r"\b([A-Za-z_]\w*)(?:\s+const)?\s*\*\s*(?:const\s+)?\w+\s*=\s*([A-Za-z_]\w*)\s*;", line)
                if m and m.group(1) != "void" and m.group(2) in void_ptrs:
                    add("R11.5", no, raw)
        for m in re.finditer(r"\b[A-Za-z_]\w*\s+[A-Za-z_]\w*\s*\[([^\]]*)\]", line):
            size = m.group(1).strip()
            if size and not re.fullmatch(r"\d+u?", size):
                add("R18.8", no, raw)
        # R15.6: a selection/iteration body must open a block on the same line
        if re.match(r"^(?:\}\s*)?(?:else\s+)?(?:if|for|while)\s*\(", line):
            depth, end = 0, -1
            for k, ch in enumerate(line):
                if ch == "(":
                    depth += 1
                elif ch == ")":
                    depth -= 1
                    if depth == 0:
                        end = k
                        break
            rest = line[end + 1 :].strip() if end >= 0 else ""
            if not rest.startswith("{") and not (rest == "" and no < len(lines) and lines[no].strip() == "{"):
                add("R15.6", no, raw)
        elif re.match(r"^(?:\}\s*)?else\b(?!\s+if)", line):
            rest = re.sub(r"^(?:\}\s*)?else", "", line).strip()
            if not rest.startswith("{") and not (rest == "" and no < len(lines) and lines[no].strip() == "{"):
                add("R15.6", no, raw)
    return findings


def call_graph_findings(path: Path, code: str) -> list[Finding]:
    """Rule 17.2: cycles in the direct + indirect call graph of the file."""
    spans = function_spans(code)
    names = {name for name, *_ in spans}
    lines_before = [code.count("\n", 0, s) + 1 for _, s, _, _ in spans]
    edges: dict[str, set[str]] = {n: set() for n in names}
    taken: set[str] = set()
    indirect: set[str] = set()
    # #5769: function-pointer objects anywhere in the file: (*name)(...) /
    # (*const name)(...) declarators and aura_sub_fn_<sig>-typed variables
    # (aura_sub_fnN before #5770). A call through one may reach any function
    # whose address is taken.
    fp_vars = set(re.findall(r"\(\s*\*\s*(?:const\s+)?([A-Za-z_]\w*)\s*\)\s*\(", code))
    fp_vars |= set(re.findall(r"\baura_sub_fn(?:\d+|_\w+)\s+(?:const\s+)?([A-Za-z_]\w*)", code))
    # an address taken outside any function body (a file-scope initialiser)
    pos = 0
    for _, s, e, _ in sorted(spans, key=lambda t: t[1]):
        for m in re.finditer(r"\b([A-Za-z_]\w*)\b(\s*\()?", code[pos:s]):
            if m.group(1) in names and not m.group(2):
                taken.add(m.group(1))
        pos = e
    for m in re.finditer(r"\b([A-Za-z_]\w*)\b(\s*\()?", code[pos:]):
        if m.group(1) in names and not m.group(2):
            taken.add(m.group(1))
    for name, s, e, params in spans:
        body = code[s:e]
        fn_params = set(re.findall(r"aura_sub_fn(?:\d+|_\w+)\s+(\w+)", params)) | fp_vars
        for m in re.finditer(r"\b([A-Za-z_]\w*)\b(\s*\()?", body):
            ident, call = m.group(1), m.group(2)
            if ident in names:
                edges[name].add(ident)
                if not call:
                    taken.add(ident)
            elif ident in fn_params and call:
                indirect.add(name)
    for name in indirect:
        edges[name] |= taken
    findings = []
    line_of = {name: ln for (name, *_), ln in zip(spans, lines_before, strict=True)}
    for start in sorted(names):
        stack, seen = [start], set()
        while stack:
            cur = stack.pop()
            for nxt in edges.get(cur, ()):
                if nxt == start:
                    findings.append(Finding("R17.2", str(path), line_of[start], start, f"{start} reaches itself"))
                    stack = []
                    break
                if nxt not in seen:
                    seen.add(nxt)
                    stack.append(nxt)
    return findings


def compile_findings(path: Path, cc: str) -> list[Finding]:
    flags = [f for group in COMPILER_FLAGS.values() for f in group]
    cmd = [cc, *flags, "-fsyntax-only", "-I", str(path.parent), str(path)]
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
    if r.returncode == 0:
        return []
    return [Finding("compiler", str(path), 0, "", r.stderr.strip()[:2000] or "compiler failed")]


def load_deviations(path: Path) -> tuple[list[dict], list[str]]:
    data = json.loads(path.read_text())
    problems = []
    devs = data.get("deviations", [])
    for d in devs:
        did = d.get("id", "?")
        for key in ("id", "rule", "scope", "reason", "review"):
            if not d.get(key):
                problems.append(f"deviation {did}: missing {key}")
        review = d.get("review") or {}
        if not isinstance(review, dict) or not review.get("verdict"):
            problems.append(f"deviation {did}: review needs a verdict")
        elif review.get("verdict") != "accepted":
            problems.append(f"deviation {did}: verdict is {review.get('verdict')!r}, not accepted")
        if d.get("rule") not in RULES:
            problems.append(f"deviation {did}: unknown rule {d.get('rule')!r}")
    return devs, problems


def covered(f: Finding, d: dict) -> bool:
    if d.get("rule") != f.rule:
        return False
    scope = d.get("scope") or {}
    if not fnmatch.fnmatch(Path(f.file).name, scope.get("file", "*")):
        return False
    if "function" in scope and not fnmatch.fnmatch(f.function, scope["function"]):
        return False
    return "pattern" not in scope or re.search(scope["pattern"], f.text) is not None


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("files", nargs="+", type=Path)
    ap.add_argument("--deviations", type=Path, default=DEFAULT_DEVIATIONS)
    ap.add_argument("--cc", default=None)
    ap.add_argument("--no-compile", action="store_true")
    ap.add_argument("--json", action="store_true")
    args = ap.parse_args(argv)

    devs, problems = load_deviations(args.deviations)
    cc = args.cc or next((c for c in ("cc", "gcc", "clang") if shutil.which(c)), None)
    findings: list[Finding] = []
    for path in args.files:
        if not path.is_file():
            print(f"subset_c_misra: no such file: {path}", file=sys.stderr)
            return 2
        code = strip_comments_and_strings(path.read_text())
        findings += scan_text(path, code)
        if path.suffix == ".c":
            findings += call_graph_findings(path, code)
            if not args.no_compile:
                if cc is None:
                    problems.append("no C compiler for the compiler-checked rules (pass --no-compile to skip)")
                else:
                    findings += compile_findings(path, cc)
    undocumented = [f for f in findings if not any(covered(f, d) for d in devs)]
    used = {d["id"] for d in devs if any(covered(f, d) for f in findings)}
    if args.json:
        print(
            json.dumps(
                {
                    "findings": [f.as_dict() for f in findings],
                    "undocumented": [f.as_dict() for f in undocumented],
                    "deviations_used": sorted(used),
                    "problems": problems,
                },
                indent=2,
            )
        )
    else:
        for f in undocumented:
            title = RULES.get(f.rule, ("", "compiler-checked rules"))[1]
            print(f"{f.file}:{f.line}: {f.rule} ({title}) undocumented deviation in {f.function or '<file>'}: {f.text}")
        for p in problems:
            print(f"deviation record: {p}")
        print(
            f"subset_c_misra: {len(args.files)} file(s), {len(findings)} finding(s), "
            f"{len(findings) - len(undocumented)} covered by {len(used)} deviation(s), "
            f"{len(undocumented)} undocumented"
        )
    return 1 if (undocumented or problems) else 0


if __name__ == "__main__":
    sys.exit(main())
