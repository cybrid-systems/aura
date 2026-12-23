#!/usr/bin/env python3
# module: scripts/coverage/modules/type_sidecars.py
"""Every .aura-type names a sibling module and only exported bindings.

The loader reads `{module}.aura-type` from the same directory as
`{module}.aura`. A sidecar with no module is never loaded. A declared
name that the module does not export is not that module's signature.

The scope is `lib/std` and `lib/contrib`. Other trees (tests, fixtures)
are ignored. `--root DIR` scans that directory instead, so a wrong name
or an orphan sidecar can be shown without editing this tree. `--self-test`
checks that those two failures name the file.

Paths this check reads, so a later --changed run selects it:
  lib/std
  lib/contrib
"""

from __future__ import annotations

import argparse
import re
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
SCOPES = (ROOT / "lib" / "std", ROOT / "lib" / "contrib")
TOKEN_RE = re.compile(r"[A-Za-z0-9_:+*?!<>=./>-]+")


def export_names(text: str) -> set[str]:
    """Atoms inside every top-level (export ...) form."""
    names: set[str] = set()
    cursor = 0
    while True:
        match = re.search(r"\(export\b", text[cursor:])
        if match is None:
            return names
        start = cursor + match.start()
        depth = 0
        end = None
        for index, char in enumerate(text[start:], start):
            if char == "(":
                depth += 1
            elif char == ")":
                depth -= 1
                if depth == 0:
                    end = index + 1
                    break
        if end is None:
            return names
        body = text[start:end]
        body = re.sub(r";[^\n]*", " ", body)
        body = re.sub(r'"(?:\\.|[^"\\])*"', " ", body)
        for token in TOKEN_RE.findall(body):
            if token != "export":
                names.add(token)
        cursor = end


def declared_names(text: str) -> list[tuple[int, str]]:
    """(line, name) from `name: params -> ret`, using the last arrow."""
    found: list[tuple[int, str]] = []
    for lineno, raw in enumerate(text.splitlines(), 1):
        line = raw.split(";", 1)[0].strip()
        if "->" not in line:
            continue
        arrow = line.rfind("->")
        colon = line.rfind(":", 0, arrow)
        if colon < 0:
            continue
        name = line[:colon].strip()
        if name:
            found.append((lineno, name))
    return found


def scan(scope: Path) -> list[str]:
    if not scope.is_dir():
        return [f"{scope}: not a directory"]
    failures: list[str] = []
    for side in sorted(scope.rglob("*.aura-type")):
        if not side.is_file():
            continue
        module = side.with_suffix(".aura")
        try:
            shown = str(side.relative_to(ROOT))
        except ValueError:
            shown = str(side)
        if not module.is_file():
            failures.append(f"{shown}: no sibling module")
            continue
        exported = export_names(module.read_text(encoding="utf-8"))
        for lineno, name in declared_names(side.read_text(encoding="utf-8")):
            if name not in exported:
                failures.append(f"{shown}:{lineno}: {name} is not exported by {module.name}")
    return failures


def self_test() -> list[str]:
    """The checker fails an orphan and a wrong name, and names the file."""
    problems: list[str] = []
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        orphan = root / "orphan.aura-type"
        orphan.write_text("nope: Any -> Any\n", encoding="utf-8")
        orphan_report = "\n".join(scan(root))
        if "orphan.aura-type" not in orphan_report:
            problems.append("self-test: an orphan sidecar was not named")
        package = root / "pkg"
        package.mkdir()
        (package / "mod.aura").write_text("(export real)\n(define (real) 1)\n", encoding="utf-8")
        bad = package / "mod.aura-type"
        bad.write_text("nope: Any -> Any\n", encoding="utf-8")
        orphan.unlink()
        bad_report = "\n".join(scan(root))
        if "mod.aura-type" not in bad_report or "nope" not in bad_report:
            problems.append("self-test: a wrong declared name was not named")
        bad.write_text("real: -> Any\n", encoding="utf-8")
        clean = scan(root)
        if clean:
            problems.append("self-test: a matching sidecar failed: " + "; ".join(clean))
    return problems


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="type sidecar sibling and export check")
    parser.add_argument("--root", type=Path, help="scan this directory instead of lib/std and lib/contrib")
    parser.add_argument("--self-test", action="store_true", help="run only the failure fixture")
    args = parser.parse_args(argv)
    if args.self_test:
        problems = self_test()
    elif args.root is not None:
        problems = scan(args.root)
    else:
        problems = self_test()
        for scope in SCOPES:
            problems.extend(scan(scope))
    if problems:
        for line in problems:
            print(line, file=sys.stderr)
        return 1
    if args.self_test:
        print("type sidecars: self-test ok")
    else:
        print("type sidecars: ok")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
