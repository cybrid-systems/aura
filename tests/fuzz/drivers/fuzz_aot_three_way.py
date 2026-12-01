#!/usr/bin/env python3
"""Random programs across the interpreter, --ir, and AOT-C (#5565).

The generator reads docs/generated/aot-c-coverage.json and calls only
names classified native. define, lambda, if, try, and the fixnum
operators are the expression language; they are not inventory
primitives. Each program is one of recursion, closure, try, overflow,
or string. A three-way diff is shrunk to a smaller program that still
differs, then written under reproducers/aot-three-way/<category>/.

Nightly runs this driver. It is not a pull-request check. Exit 1 when
any diff is unclassified or any classified diff is still new.

  python3 tests/fuzz/drivers/fuzz_aot_three_way.py --quick
  python3 tests/fuzz/drivers/fuzz_aot_three_way.py --iters 40 --seed 5565
"""

from __future__ import annotations

import argparse
import json
import random
import re
import sys
import tempfile
from collections.abc import Callable
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
COVERAGE = ROOT / "docs" / "generated" / "aot-c-coverage.json"
ARCHIVE_ROOT = ROOT / "tests" / "fuzz" / "reproducers" / "aot-three-way"

CATEGORIES = ("recursion", "closure", "try", "overflow", "string")

# Surface syntax and fixnum operators. They are not rows in the
# coverage table. Every other call head must be class native, or a
# name this program defined.
SYNTAX = frozenset(
    {
        "define",
        "lambda",
        "if",
        "let",
        "begin",
        "try",
        "catch",
        "+",
        "-",
        "*",
        "=",
        "<",
        ">",
    }
)

FIX_MAX = 4611686018427387903
FIX_MIN = -4611686018427387904
_INT = re.compile(r"(?<![\w])-?\d+")


def native_names(root: Path | None = None) -> set[str]:
    path = (root or ROOT) / "docs" / "generated" / "aot-c-coverage.json"
    document = json.loads(path.read_text(encoding="utf-8"))
    return {entry["name"] for entry in document["entries"] if entry.get("class") == "native"}


def classify(category: str) -> str:
    if category in CATEGORIES:
        return category
    return "unclassified"


def call_heads(source: str) -> list[str]:
    """Named call heads. The list after lambda or define is binders, not a call."""
    heads: list[str] = []
    n = len(source)

    def skip_string(pos: int) -> int:
        pos += 1
        while pos < n and source[pos] != '"':
            if source[pos] == "\\":
                pos += 2
                continue
            pos += 1
        return pos + 1

    def atom(pos: int) -> int:
        while pos < n and source[pos] not in " \n\t()":
            if source[pos] == '"':
                return skip_string(pos)
            pos += 1
        return pos

    def form(pos: int, bind: bool) -> int:
        # pos points at '('.
        pos += 1
        while pos < n and source[pos] in " \n\t":
            pos += 1
        if pos < n and source[pos] not in "()":
            end = atom(pos)
            head = source[pos:end]
            if not bind:
                heads.append(head)
            pos = end
            if head in ("lambda", "define") and not bind:
                while pos < n and source[pos] in " \n\t":
                    pos += 1
                if pos < n and source[pos] == "(":
                    pos = form(pos, True)
        while pos < n:
            while pos < n and source[pos] in " \n\t":
                pos += 1
            if pos >= n:
                return pos
            if source[pos] == ")":
                return pos + 1
            if source[pos] == "(":
                pos = form(pos, False)
                continue
            pos = atom(pos)
        return pos

    pos = 0
    while pos < n:
        if source[pos] == '"':
            pos = skip_string(pos)
            continue
        if source[pos] == "(":
            pos = form(pos, False)
            continue
        pos += 1
    return heads


def foreign_heads(source: str, native: set[str], defined: set[str]) -> list[str]:
    return [head for head in call_heads(source) if head not in SYNTAX and head not in native and head not in defined]


def _need(native: set[str], *names: str) -> None:
    missing = [name for name in names if name not in native]
    if missing:
        raise RuntimeError("coverage table is not native for " + ", ".join(missing))


def _words(rng: random.Random, lo: int, hi: int) -> str:
    return "".join(rng.choice("abcxyz") for _ in range(rng.randint(lo, hi)))


def generate(category: str, rng: random.Random, native: set[str]) -> tuple[str, set[str]]:
    """One well-typed program and the names it defines."""
    if category == "recursion":
        _need(native, "display", "newline")
        if rng.randrange(2) == 0:
            depth = rng.randint(1, 32)
            source = (
                "(define (nest n)\n"
                "  (if (< n 1)\n"
                "      0\n"
                "      (+ 1 (nest (- n 1)))))\n"
                f"(display (nest {depth}))\n"
                "(newline)\n"
            )
            return source, {"nest"}
        depth = rng.choice((1, 8, 32, 64, 128, 256, 512, 1024, 2048))
        start = rng.randint(0, 4)
        step = rng.randint(1, 3)
        source = (
            "(define (down n acc)\n"
            "  (if (< n 1)\n"
            "      acc\n"
            "      (down (- n 1) (+ acc "
            f"{step}))))\n"
            f"(display (down {depth} {start}))\n"
            "(newline)\n"
        )
        return source, {"down"}

    if category == "closure":
        _need(native, "display", "newline", "string-append")
        if rng.randrange(2) == 0:
            captured = rng.randint(-30, 40)
            arg = rng.randint(-30, 40)
            source = (
                "(define (adder n)\n"
                "  (lambda (x) (+ x n)))\n"
                f"(define add3 (adder {captured}))\n"
                f"(display (add3 {arg}))\n"
                "(newline)\n"
            )
            return source, {"adder", "add3"}
        left = _words(rng, 1, 3)
        mid = _words(rng, 1, 3)
        right = _words(rng, 1, 3)
        source = (
            "(define (wrap a b)\n"
            "  (lambda (c) (string-append a (string-append b c))))\n"
            f'(display ((wrap "{left}" "{mid}") "{right}"))\n'
            "(newline)\n"
        )
        return source, {"wrap"}

    if category == "try":
        _need(native, "display", "newline", "error", "raise", "error?", "string-ref")
        kind = rng.randrange(3)
        if kind == 0:
            body = f'(error "{_words(rng, 1, 4)}")'
        elif kind == 1:
            body = f'(raise "{_words(rng, 1, 4)}")'
        else:
            body = f'(string-ref "ab" {rng.choice((0, 1, 5, 9))})'
        source = f"(display (try {body} (catch e (error? e))))\n(newline)\n"
        return source, set()

    if category == "overflow":
        _need(native, "display", "newline", "error?")
        kind = rng.randrange(4)
        if kind == 0:
            expr = f"(+ {FIX_MAX} 1)"
        elif kind == 1:
            expr = f"(- {FIX_MIN} 1)"
        elif kind == 2:
            expr = "(* 2147483648 2147483648)"
        else:
            expr = f"(+ {FIX_MAX - 3} {rng.randint(0, 3)})"
        source = f"(display (try {expr} (catch e (error? e))))\n(newline)\n"
        return source, set()

    if category == "string":
        _need(
            native,
            "display",
            "newline",
            "string-append",
            "string-length",
            "string-ref",
            "substring",
            "string=?",
        )
        left = _words(rng, 1, 4)
        right = _words(rng, 1, 4)
        total = len(left) + len(right)
        start = rng.randint(0, total - 1)
        end = rng.randint(start, total)
        index = rng.randint(0, total - 1)
        source = (
            f'(define s (string-append "{left}" "{right}"))\n'
            "(display (string-length s))\n"
            "(newline)\n"
            f"(display (string-ref s {index}))\n"
            "(newline)\n"
            f"(display (substring s {start} {end}))\n"
            "(newline)\n"
            f'(display (string=? s "{left}{right}"))\n'
            "(newline)\n"
        )
        return source, {"s"}

    raise ValueError(category)


def top_forms(source: str) -> list[str]:
    forms: list[str] = []
    i = 0
    n = len(source)
    while i < n:
        while i < n and source[i] in " \n\t":
            i += 1
        if i >= n:
            break
        if source[i] != "(":
            i += 1
            continue
        start = i
        depth = 0
        in_string = False
        while i < n:
            char = source[i]
            if in_string:
                if char == "\\":
                    i += 2
                    continue
                if char == '"':
                    in_string = False
                i += 1
                continue
            if char == '"':
                in_string = True
                i += 1
                continue
            if char == "(":
                depth += 1
            elif char == ")":
                depth -= 1
                if depth == 0:
                    i += 1
                    forms.append(source[start:i].strip())
                    break
            i += 1
        else:
            forms.append(source[start:].strip())
            break
    return forms


def _join(forms: list[str]) -> str:
    if not forms:
        return ""
    return "\n".join(forms) + "\n"


def shrink(source: str, still: Callable[[str], bool], limit: int = 24) -> str:
    """Drop forms, then shrink large integers, while `still` stays true."""
    forms = top_forms(source)
    steps = 0
    changed = True
    while changed and steps < limit and len(forms) > 1:
        changed = False
        for index in range(len(forms) - 1, -1, -1):
            trial = _join(forms[:index] + forms[index + 1 :])
            steps += 1
            if still(trial):
                forms = top_forms(trial)
                changed = True
                break
            if steps >= limit:
                break
    text = _join(forms)
    while steps < limit:
        matches = [match for match in _INT.finditer(text) if abs(int(match.group())) >= 10]
        if not matches:
            break
        match = max(matches, key=lambda item: abs(int(item.group())))
        number = int(match.group())
        progressed = False
        for candidate in (number // 2, 1, 0):
            steps += 1
            trial = text[: match.start()] + str(candidate) + text[match.end() :]
            if still(trial):
                text = trial
                progressed = True
                break
            if steps >= limit:
                break
        if not progressed:
            break
    return text


def archive(dest: Path, category: str, seed: int, index: int, source: str, detail: str) -> Path:
    kind = classify(category)
    folder = dest / kind
    folder.mkdir(parents=True, exist_ok=True)
    stem = folder / f"{seed}-{index}"
    stem.with_suffix(".aura").write_text(source, encoding="utf-8")
    stem.with_suffix(".diff").write_text(detail, encoding="utf-8")
    return stem.with_suffix(".aura")


def _oracle_factory() -> Callable[[str], tuple[bool, str]]:
    process = ROOT / "tests" / "python" / "process"
    if str(process) not in sys.path:
        sys.path.insert(0, str(process))
    import xmode_corpus as xmode

    def oracle(source: str) -> tuple[bool, str]:
        with tempfile.TemporaryDirectory(prefix="aura-fuzz-aot-") as temp:
            path = Path(temp) / "case.aura"
            path.write_text(source, encoding="utf-8")
            _lines, failures = xmode.three_way_report([path])
        if not failures:
            return False, ""
        return True, "\n".join(failures)

    return oracle


def run(iters: int, seed: int, archive_dir: Path | None = None) -> dict[str, int]:
    native = native_names()
    rng = random.Random(seed)
    oracle = _oracle_factory()
    dest = archive_dir or ARCHIVE_ROOT
    diffs = 0
    unclassified = 0
    for index in range(iters):
        category = CATEGORIES[index % len(CATEGORIES)]
        source, defined = generate(category, rng, native)
        foreign = foreign_heads(source, native, defined)
        if foreign:
            raise RuntimeError(f"{category} emitted non-native heads {foreign}")
        failed, detail = oracle(source)
        if not failed:
            continue
        shrunk = shrink(source, lambda text: oracle(text)[0])
        kind = classify(category)
        archive(dest, kind, seed, index, shrunk, detail)
        diffs += 1
        if kind == "unclassified":
            unclassified += 1
        print(f"diff {kind} seed={seed} index={index}", flush=True)
    summary = {"cases": iters, "diffs": diffs, "unclassified": unclassified}
    print(
        f"aot-three-way: cases={iters} diffs={diffs} unclassified={unclassified}",
        flush=True,
    )
    return summary


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--quick", action="store_true", help="one program per category")
    parser.add_argument("--iters", type=int, default=None)
    parser.add_argument("--seed", type=int, default=5565)
    parser.add_argument("--json", action="store_true")
    parser.add_argument("--archive", type=Path, default=None)
    args = parser.parse_args(argv)
    if args.iters is not None:
        iters = args.iters
    elif args.quick:
        iters = len(CATEGORIES)
    else:
        iters = 25
    if iters < 1:
        print("iters must be positive", file=sys.stderr)
        return 2
    summary = run(iters, args.seed, args.archive)
    if args.json:
        print(json.dumps(summary), flush=True)
    if summary["unclassified"] or summary["diffs"]:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
