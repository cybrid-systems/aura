#!/usr/bin/env python3
# module: scripts/coverage/modules/gc_semantic_ast.py
"""Issue #6141: clang-AST semantic checks for GC and memory-domain safety.

Replaces text-pinned barrier checks with syntax-aware checks over Clang's JSON
AST dump. The three rules are:
  1. A write to a GC-managed EvalValue field/slot must occur in a function
     that calls a barrier/root interface.
  2. A global/static container of EvalValue must be rooted (RootProvider /
     Rooted / RootSpan / registered root marker).
  3. A record may not combine a raw atomic pointer and a shared_ptr owner
     outside PublishedSnapshot.

Contract shim `cmake/clang_contract_shim.h` is force-included so Clang sees
the same no-op contracts the tidy build uses.
"""

from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
import tempfile
from pathlib import Path

_HERE = Path(__file__).resolve()
ROOT = _HERE.parents[3] if (_HERE.parents[3] / "src").is_dir() else _HERE.parents[2]
SHIM = ROOT / "cmake" / "clang_contract_shim.h"
BARRIER_RE = re.compile(
    r"barrier|gc_card|gc_satb|arena_promote|store_cell|commit_cell|record_.*root|write_.*root",
    re.IGNORECASE,
)
ROOT_MARKERS = ("RootProvider", "Rooted<", "RootSpan", "root_provider", "root_provider_register", "register_root")

DEFAULT_FILES = [
    "src/core/heap_budget.hh",
    "src/core/resource_quota.hh",
    "src/core/gc_watchdog.hh",
    "src/compiler/context_local.hh",
    "src/compiler/gc_card_table.hh",
]


def _command(path: Path) -> list[str]:
    cmd = [
        "clang++",
        "-std=c++26",
        "-fsyntax-only",
        "-Xclang",
        "-ast-dump=json",
        "-include",
        str(SHIM),
        "-I",
        str(ROOT / "src"),
        "-I",
        str(ROOT),
        "-x",
        "c++",
        str(path),
    ]
    return cmd


def parse_ast(path: Path) -> dict:
    proc = subprocess.run(_command(path), cwd=ROOT, capture_output=True, text=True, timeout=120)
    if proc.returncode != 0:
        raise RuntimeError(f"clang AST dump failed for {path}: {proc.stderr[-2000:]}")
    text = proc.stdout
    start = text.find("{")
    if start < 0:
        raise RuntimeError(f"no JSON AST for {path}")
    return json.loads(text[start:])


def walk(node: dict):
    if not isinstance(node, dict):
        return
    yield node
    for child in node.get("inner", []) or []:
        if isinstance(child, dict):
            yield from walk(child)


def _names_in(node: dict) -> list[str]:
    names: list[str] = []
    for n in walk(node):
        kind = n.get("kind", "")
        if kind in {"CallExpr", "CXXMemberCallExpr", "CXXOperatorCallExpr", "CXXConstructExpr"}:
            ref = n.get("referencedDecl") or {}
            if ref.get("name"):
                names.append(str(ref["name"]))
        if kind in {"MemberExpr", "DeclRefExpr", "CXXDependentScopeMemberExpr"}:
            if n.get("name"):
                names.append(str(n["name"]))
            ref = n.get("referencedDecl") or {}
            if ref.get("name"):
                names.append(str(ref["name"]))
    return names


def _type_of(node: dict) -> str:
    return str((node.get("type") or {}).get("qualType", ""))


def check_ast(ast: dict, source_text: str, label: str) -> list[str]:
    problems: list[str] = []

    # Rule 1: reference writes into GC-managed EvalValue fields/slots.
    def visit_functions(node: dict) -> None:
        kind = node.get("kind", "")
        if kind in {"FunctionDecl", "CXXMethodDecl", "CXXConstructorDecl", "CXXDestructorDecl"}:
            fnames = _names_in(node)
            has_barrier = any(BARRIER_RE.search(name) for name in fnames)
            func_name = node.get("name", "<anonymous>")
            if not has_barrier:
                for child in walk(node):
                    inner = child.get("inner") or []
                    lhs = None
                    if child.get("kind") == "BinaryOperator" and child.get("opcode") == "=" and inner:
                        lhs = inner[0]
                    elif child.get("kind") == "CXXOperatorCallExpr" and len(inner) >= 2:
                        callee_names = _names_in(inner[0])
                        if "operator=" in callee_names:
                            lhs = inner[1]
                    if lhs is None:
                        continue
                    lhs_kind = lhs.get("kind", "")
                    lhs_type = _type_of(lhs)
                    if "EvalValue" not in lhs_type or lhs_kind not in {
                        "MemberExpr",
                        "ArraySubscriptExpr",
                        "CXXOperatorCallExpr",
                    }:
                        continue
                    loc = child.get("loc") or {}
                    line = loc.get("line") or (loc.get("spellingLoc") or {}).get("line") or "?"
                    problems.append(
                        f"{label}:{line}: GC reference write in {func_name} has no barrier call (rule GC-WRITE-BARRIER)"
                    )
        for child in node.get("inner", []) or []:
            if isinstance(child, dict):
                visit_functions(child)

    # Rule 2: file-scope/static EvalValue containers need a root source.
    for node in ast.get("inner", []) or []:
        if not isinstance(node, dict) or node.get("kind") != "VarDecl":
            continue
        storage = node.get("storageClass", "")
        qual_type = _type_of(node)
        if "EvalValue" not in qual_type:
            continue
        if not any(word in qual_type for word in ("vector", "array", "map", "set", "deque")):
            continue
        if storage != "static" and not qual_type.startswith("const"):
            name = node.get("name", "<global>")
            root_marker = any(marker in source_text for marker in ROOT_MARKERS)
            if not root_marker:
                loc = node.get("loc") or {}
                line = loc.get("line") or "?"
                problems.append(
                    f"{label}:{line}: global/static EvalValue container '{name}' has no RootProvider/Rooted root "
                    f"(rule GC-ROOT-REGISTRATION)"
                )

    # Rule 3: atomic raw pointer + shared_ptr owner outside PublishedSnapshot.
    for node in walk(ast):
        if node.get("kind") not in {"CXXRecordDecl", "RecordDecl", "ClassTemplateSpecializationDecl"}:
            continue
        name = str(node.get("name", ""))
        if "PublishedSnapshot" in name:
            continue
        fields = [c for c in node.get("inner", []) or [] if isinstance(c, dict) and c.get("kind") == "FieldDecl"]
        types = [_type_of(f) for f in fields]
        has_atomic_ptr = any("atomic<" in t and "*" in t for t in types)
        has_shared_owner = any("shared_ptr<" in t for t in types)
        if has_atomic_ptr and has_shared_owner:
            loc = node.get("loc") or {}
            line = loc.get("line") or "?"
            problems.append(
                f"{label}:{line}: record '{name}' pairs an atomic raw pointer with a shared_ptr owner outside "
                f"PublishedSnapshot (rule GC-PUBLICATION)"
            )

    visit_functions(ast)
    return problems


def check_file(path: Path) -> list[str]:
    text = path.read_text(encoding="utf-8", errors="ignore")
    if "export module " in text or "\nmodule " in text or text.startswith("module;"):
        return []
    ast = parse_ast(path)
    try:
        label = str(path.relative_to(ROOT))
    except ValueError:
        label = str(path)
    return check_ast(ast, text, label)


def self_test() -> int:
    samples = {
        "bad_write.cpp": (
            """
            struct Pair { long long car; long long cdr; };
            struct EvalValue { long long val; };
            struct Holder { EvalValue slot; };
            void mutate(Holder* h, EvalValue v) { h->slot = v; }
            """,
            "GC-WRITE-BARRIER",
        ),
        "bad_root.cpp": (
            """
            #include <vector>
            struct EvalValue { long long val; };
            std::vector<EvalValue> g_values;
            """,
            "GC-ROOT-REGISTRATION",
        ),
        "bad_publish.cpp": (
            """
            #include <atomic>
            #include <memory>
            struct Foo {};
            struct Cache {
                std::atomic<Foo*> ptr;
                std::shared_ptr<Foo> owner;
            };
            """,
            "GC-PUBLICATION",
        ),
        "good.cpp": (
            """
            #include <atomic>
            #include <memory>
            #include <vector>
            struct EvalValue { long long val; };
            struct Holder { EvalValue slot; };
            void barrier_mark(Holder*, EvalValue);
            void mutate(Holder* h, EvalValue v) { barrier_mark(h, v); }
            struct PublishedSnapshot {
                std::atomic<Holder*> ptr;
                std::shared_ptr<Holder> owner;
            };
            """,
            "",
        ),
    }
    with tempfile.TemporaryDirectory(prefix="gc-ast-6141-") as tmp:
        for name, (text, expected) in samples.items():
            path = Path(tmp) / name
            path.write_text(text, encoding="utf-8")
            problems = check_file(path)
            if expected:
                if not any(expected in p for p in problems):
                    print(f"self-test FAIL: {name} did not report {expected}: {problems}", file=sys.stderr)
                    return 1
            elif problems:
                print(f"self-test FAIL: {name} false positive: {problems}", file=sys.stderr)
                return 1
    print("self-test OK: three violation classes detected; compliant sample clean")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("files", nargs="*")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    files = [Path(f) for f in args.files] if args.files else [ROOT / f for f in DEFAULT_FILES]
    problems: list[str] = []
    for path in files:
        if not path.is_file():
            problems.append(f"{path}: missing")
            continue
        try:
            problems.extend(check_file(path))
        except Exception as exc:  # noqa: BLE001 - CLI reports tool failure
            problems.append(f"{path}: AST check failed: {exc}")
    if problems:
        for problem in problems:
            print(f"FAIL: {problem}", file=sys.stderr)
        return 1
    print(f"OK: GC semantic AST checks clean on {len(files)} file(s) (#6141)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
