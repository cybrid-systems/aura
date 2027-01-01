#!/usr/bin/env python3
"""Generate the AOT-C primitive coverage table (#5552).

Reads docs/generated/primitive-inventory.json and writes
docs/generated/aot-c-coverage.json. Every inventory name is one of:

  native            the C image implements it, and a diff program calls it
  reject-nontarget  a category #5551 refuses (eval, mutate, fiber, ...)
  todo              planned, tagged with a batch (#5557 B1–B6, E1, host)

A name that matches no rule is an error. Adding a primitive fails this
check until the name is classified here. A native row whose diff program
is missing, or does not call the primitive, is also an error.

  python3 scripts/coverage/checks/gen_aot_c_coverage.py           # write
  python3 scripts/coverage/checks/gen_aot_c_coverage.py --check   # drift
  python3 scripts/coverage/checks/gen_aot_c_coverage.py --progress
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
INVENTORY = ROOT / "docs" / "generated" / "primitive-inventory.json"
OUT = ROOT / "docs" / "generated" / "aot-c-coverage.json"

# One program calls every native primitive. The three-way gate runs it.
NATIVE_DIFF = "tests/cross_mode/three_way/native_core.aura"
NATIVE = frozenset(
    {
        "display",
        "json-encode",
        "json-parse",
        "write",
        "newline",
        "car",
        "cdr",
        "cons",
        "list",
        "length",
        "null?",
        "pair?",
        "quotient",
        "remainder",
        "vector",
        "vector-ref",
        "vector-set!",
        "vector-length",
        "vector?",
        "hash",
        "hash-ref",
        "hash-set!",
        "string-length",
        "string-ref",
        "error",
        "error?",
        "raise",
        # Issue #5682: registered pure primitives now implemented by lib/rt.
        "bitwise-and",
        "bitwise-ior",
        "bitwise-xor",
        "bitwise-not",
        "bit-count",
        "integer-length",
        "arithmetic-shift",
        "string-upcase",
        "string-downcase",
        "string-fnv1-32",
        "string-split-words",
        "caaaar",
        "caaadr",
        "caadar",
        "caaddr",
        "cadaar",
        "cadadr",
        "caddar",
        "cadddr",
        "cdaaar",
        "cdaadr",
        "cdadar",
        "cdaddr",
        "cddaar",
        "cddadr",
        "cdddar",
        "cddddr",
        # Issue #5690: wall/steady clocks.
        "current-time",
        "current-time-ms",
        "monotonic-ms",
    }
)

# (category, exact names, prefixes). First match wins.
NON_TARGET: tuple[tuple[str, frozenset[str], tuple[str, ...]], ...] = (
    ("eval", frozenset({"eval"}), ("eval-", "eval:")),
    (
        "mutate",
        frozenset({"mutate", "typed-mutate-atomic", "rollback", "rollback-since"}),
        ("mutate:", "mutate-", "mutation-", "mutation-log:"),
    ),
    ("fiber", frozenset(), ("fiber:", "mutex:", "cond:")),
    ("channel", frozenset(), ("channel:",)),
    ("offload", frozenset(), ("offload:",)),
    (
        "orch",
        frozenset({"intend", "intend-analytics", "intend-history", "parallel-intend"}),
        ("orch:", "orchestration:"),
    ),
    ("agent", frozenset(), ("agent:", "_agent:", "approval:")),
    ("bus", frozenset({"send", "recv", "broadcast", "reply", "my-id"}), ("bus:", "bus-")),
    ("evo", frozenset({"evolve-strategy"}), ("evo:", "selfevo:")),
    ("llm", frozenset(), ("llm:", "llm-")),
    (
        "workspace",
        frozenset({"serialize-workspace", "deserialize-workspace"}),
        ("workspace", "ws:"),
    ),
    ("query", frozenset({"query"}), ("query:", "query-")),
    # Issue #5682: names that exist only inside the compiler/runtime or are
    # deliberately random; AOT-C refuses them with a located refusal.
    (
        "internal",
        frozenset(
            {
                "%csv-parse",
                "%pso-advance",
                "%url-decode",
                "%url-encode",
                "aot:freeze-host",
                "with-request-arena",
                "top-ref",
                "eof-object",
                "secret-read",
            }
        ),
        ("%", "aot:"),
    ),
    ("uuid", frozenset({"uuid-v4", "uuid-v4-compact"}), ("uuid-",)),
)

# (batch, exact names, prefixes). Applied after native and non-target.
TODO: tuple[tuple[str, frozenset[str], tuple[str, ...]], ...] = (
    (
        "B1",
        frozenset(
            {
                "abs",
                "acos",
                "asin",
                "atan",
                "ceil",
                "ceiling",
                "cos",
                "exact",
                "exact->inexact",
                "exact?",
                "exp",
                "floor",
                "float?",
                "gcd",
                "inexact",
                "inexact->exact",
                "inexact?",
                "integer?",
                "lcm",
                "log",
                "log10",
                "max",
                "min",
                "mod",
                "modulo",
                "number?",
                "pow",
                "round",
                "sin",
                "sqrt",
                "tan",
                "trunc",
                "truncate",
                "equal?",
                "eqv?",
            }
        ),
        (),
    ),
    (
        "B5",
        frozenset(
            {
                "boolean?",
                "datum->string",
                "gensym",
                "integer->char",
                "keyword->string",
                "keyword?",
                "number->string",
                "procedure?",
                "string->number",
                "symbol-append",
                "symbol?",
                "type?",
                "void",
                "void?",
            }
        ),
        (),
    ),
    (
        "B2",
        frozenset(
            {
                "append",
                "assv",
                "caaar",
                "caadr",
                "caar",
                "cadar",
                "caddr",
                "cadr",
                "cdaar",
                "cdadr",
                "cdar",
                "cddar",
                "cdddr",
                "cddr",
                "filter",
                "foldl",
                "for-each",
                "list->string",
                "list->vector",
                "list-ref",
                "list-sort",
                "list?",
                "map",
                "member",
                "memv",
                "reverse",
                "set-car!",
                "set-cdr!",
                "take",
                "drop",
            }
        ),
        (),
    ),
    ("B3", frozenset(), ("string", "char", "substring")),
    (
        "B4",
        frozenset(
            {
                "make-vector",
                "make-f64vector",
                "immutable-hash",
                "immutable-hash?",
                "f32-bytes->f64vector",
            }
        ),
        ("vector", "hash", "ihash-", "f64vector", "bytes"),
    ),
    ("B6", frozenset({"format"}), ()),
    # Issue #5723: Aho-Corasick and vector host primitives (ac:*, vec:*).
    # They are native library code, not AOT-C emittable; refused with a
    # located refusal until lib/rt grows a body for them.
    # Issue #5741: the persistent vector has no lib/rt body yet, so AOT-C
    # refuses it with a located error, same as the #5723 natives above.
    (
        "B7",
        frozenset({"immutable-vector", "immutable-vector?"}),
        ("ac:", "vec:", "ivector-"),
    ),
    (
        "E1",
        frozenset(
            {
                "aura-executable-path",
                "char-ready?",
                "current-time",
                "current-time-ms",
                "exit",
                "getenv",
                "import",
                "load",
                "load-module",
                "make-directory",
                "monotonic-ms",
                "read",
                "use",
                "write-file",
            }
        ),
        ("read-",),
    ),
    (
        "host",
        frozenset(
            {
                "%base64-decode",
                "%base64-encode",
                "%hex-decode",
                "%hex-encode",
                "*allow-macro-inline*",
                "api-reference",
                "apply",
                "apply-fix",
                "arena-offset",
                "assert",
                "auto-rollback-on-panic",
                "capability-stack",
                "capability?",
                "check",
                "check-capability",
                "check-module-signature",
                "check-preconditions",
                "check-success",
                "check=",
                "declare-type",
                "define-linear",
                "define-lookup",
                "define-strategy",
                "diagnose",
                "eof-object?",
                "gc",
                "gc-freeze",
                "gc-heap",
                "gc-heap-reset!",
                "gc-module",
                "gc-temp",
                "generate-type-sigs",
                "get-inferred-type",
                "get-memory-policy",
                "memory-pressure",
                "module-get",
                "module-keys",
                "module?",
                "panic-auto-rollback?",
                "panic-checkpoint",
                "panic-restore",
                "panic-safe-source",
                "pin-stable-refs",
                "pin-table-size",
                "prim-cold-dispatch-fallback",
                "prim-hot-dispatch-hits",
                "reflect-members",
                "reflect-module-exports",
                "reflect-type",
                "regex-find",
                "regex-match?",
                "regex-replace",
                "regex-split",
                "register-predicate!",
                "register-strategy!",
                "run-tests",
                "session-active?",
                "set-memory-policy",
                "strategy-field",
                "strategy-inspect",
                "strategy-set-field!",
                "suggest-annotation-at",
                "syntax-marker",
                "type-of",
                "type-registry-compact",
                "typecheck-current",
                "typecheck-incremental",
                "typecheck-status",
                "unpin-stable-refs",
                "while",
                "with-capability",
                "with-pinned",
                "json-encode",
                "json-get-string",
                "json-parse",
                "…",
            }
        ),
        (
            "ast:",
            "atomic:",
            "arena:",
            "aot:",
            "closure:",
            "compile:",
            "dirty:",
            "edsl:",
            "engine:",
            "evaluator:",
            "hot-swap:",
            "hygiene:",
            "ir-cache-v2:",
            "jit:",
            "m4-",
            "primitive:",
            "primitives:",
            "reflect:",
            "resource:",
            "runtime:",
            "scheduler:",
            "security:",
            "session:",
            "stats:",
            "stdlib:",
            "strategy:",
            "string-pool:",
            "syntax:",
            "synthesize:",
            "type:",
            "verify:",
        ),
    ),
)

NON_TARGET_CATEGORIES = (
    "eval",
    "mutate",
    "fiber",
    "channel",
    "offload",
    "orch",
    "agent",
    "bus",
    "evo",
    "llm",
    "workspace",
    "query",
    "internal",
    "uuid",
)

INVENTORY_BUCKETS = (
    "compile",
    "engine",
    "mutate",
    "other",
    "query",
    "stats-like",
    "workspace",
)


def inventory_bucket(name: str) -> str:
    """Same buckets as check_domain_misc.classify_public."""
    if name.endswith("-stats") or name.endswith("-stats-hash") or "-stats-" in name:
        return "stats-like"
    if name.startswith("query:") or name.startswith("query-"):
        return "query"
    if name.startswith("mutate:") or name.startswith("mutate-"):
        return "mutate"
    if name.startswith("compile:") or name.startswith("compile-"):
        return "compile"
    if name.startswith("workspace:") or name.startswith("workspace-"):
        return "workspace"
    if name.startswith("engine:") or name.startswith("stats:"):
        return "engine"
    return "other"


def _hit(name: str, exact: frozenset[str], prefixes: tuple[str, ...]) -> bool:
    if name in exact:
        return True
    return any(name.startswith(prefix) for prefix in prefixes)


def prefix_rules() -> list[dict[str, str]]:
    """Prefix rows #5551 applies when a name is not an exact inventory entry.

    Order matches classify(): non-target prefixes, then string-pool: (host,
    before the B3 string prefix), then the todo prefixes. B1–B5 exact rows
    are native. Their prefixes stay todo so an unknown `char-*` or `hash-*`
    name is still a missing primitive. A module function with that shape
    (`char-upper-case?`, `hash-set`) is not this row; the emitter walks the
    function body instead.
    """
    rules: list[dict[str, str]] = []
    for category, _exact, prefixes in NON_TARGET:
        for prefix in prefixes:
            rules.append({"class": "reject-nontarget", "category": category, "prefix": prefix})
    rules.append({"class": "todo", "batch": "host", "prefix": "string-pool:"})
    for batch, _exact, prefixes in TODO:
        for prefix in prefixes:
            rules.append({"class": "todo", "batch": batch, "prefix": prefix})
    return rules


# B1–B5 are implemented in lib/rt/prim.c (#5557). B6 (format) stays todo.
DONE_BATCHES = frozenset({"B1", "B2", "B3", "B4", "B5"})


def classify(name: str) -> dict[str, str] | None:
    """Return the coverage record, or None when the name has no rule."""
    if name in NATIVE:
        return {"class": "native", "diff": NATIVE_DIFF}
    for category, exact, prefixes in NON_TARGET:
        if _hit(name, exact, prefixes):
            return {"class": "reject-nontarget", "category": category}
    # string-pool: is a host heap tool. The string- prefix below is B3.
    if name.startswith("string-pool:"):
        return {"class": "todo", "batch": "host"}
    for batch, exact, prefixes in TODO:
        if _hit(name, exact, prefixes):
            if batch in DONE_BATCHES:
                return {"class": "native", "diff": NATIVE_DIFF}
            return {"class": "todo", "batch": batch}
    return None


def load_inventory() -> dict:
    return json.loads(INVENTORY.read_text(encoding="utf-8"))


def build(inventory: dict | None = None) -> tuple[dict, list[str]]:
    """Return (document, unclassified names)."""
    inventory = inventory if inventory is not None else load_inventory()
    names = list(inventory["names"])
    entries = []
    missing: list[str] = []
    by_class = {"native": 0, "reject-nontarget": 0, "todo": 0}
    by_batch: dict[str, int] = {batch: 0 for batch, _exact, _prefixes in TODO}
    by_nontarget: dict[str, int] = {category: 0 for category in NON_TARGET_CATEGORIES}
    by_inventory: dict[str, dict[str, int]] = {
        bucket: {"native": 0, "reject-nontarget": 0, "todo": 0} for bucket in INVENTORY_BUCKETS
    }
    for name in names:
        row = classify(name)
        if row is None:
            missing.append(name)
            continue
        record = {"name": name, **row}
        entries.append(record)
        klass = row["class"]
        by_class[klass] += 1
        bucket = inventory_bucket(name)
        by_inventory[bucket][klass] += 1
        if klass == "todo":
            by_batch[row["batch"]] = by_batch.get(row["batch"], 0) + 1
        elif klass == "reject-nontarget":
            by_nontarget[row["category"]] = by_nontarget.get(row["category"], 0) + 1
    fresh_counts = {bucket: 0 for bucket in INVENTORY_BUCKETS}
    for name in names:
        fresh_counts[inventory_bucket(name)] += 1
    document = {
        "schema": 1,
        "source": "docs/generated/primitive-inventory.json",
        "count": len(names),
        "inventory_categories": inventory.get("categories", {}),
        "classified_categories": fresh_counts,
        "progress": {
            "by_class": by_class,
            "by_batch": dict(sorted(by_batch.items())),
            "by_nontarget": dict(sorted(by_nontarget.items())),
            "by_inventory_category": by_inventory,
        },
        "prefix_rules": prefix_rules(),
        "entries": entries,
    }
    return document, missing


def render(document: dict) -> str:
    return json.dumps(document, indent=2, ensure_ascii=False) + "\n"


def diff_problems(document: dict) -> list[str]:
    """Native rows must name a program that calls the primitive."""
    problems: list[str] = []
    seen: dict[str, str] = {}
    for row in document["entries"]:
        if row["class"] != "native":
            continue
        diff = row.get("diff") or ""
        if not diff:
            problems.append(f"{row['name']}: native entry has no diff program")
            continue
        seen.setdefault(diff, "")
        path = ROOT / diff
        if not path.is_file():
            problems.append(f"{row['name']}: diff program missing: {diff}")
            continue
        if diff not in seen or seen[diff] == "":
            seen[diff] = path.read_text(encoding="utf-8")
        text = seen[diff]
        name = row["name"]
        if re.search(r"(^|[\s(])" + re.escape(name) + r"($|[\s)])", text) is None:
            problems.append(f"{name}: {diff} does not call it")
    return problems


def alignment_problems(inventory: dict, document: dict) -> list[str]:
    problems: list[str] = []
    inv_names = list(inventory["names"])
    cov_names = [row["name"] for row in document["entries"]]
    if cov_names != inv_names:
        problems.append("coverage names are not the inventory names in order")
    header = inventory.get("categories", {})
    fresh = document["classified_categories"]
    if header != fresh:
        problems.append(f"inventory category header {header} != names {fresh}")
    if sum(fresh.values()) != len(inv_names):
        problems.append("inventory category counts do not add up to the name list")
    return problems


def print_progress(document: dict) -> None:
    progress = document["progress"]
    print(f"aot-c coverage: {document['count']} names")
    print("  by class:")
    for key, count in progress["by_class"].items():
        print(f"    {key:18} {count}")
    print("  by batch:")
    for key, count in progress["by_batch"].items():
        print(f"    {key:18} {count}")
    print("  by non-target category:")
    for key, count in progress["by_nontarget"].items():
        print(f"    {key:18} {count}")
    print("  by inventory category:")
    for bucket, counts in progress["by_inventory_category"].items():
        print(
            f"    {bucket:12} native {counts['native']:3}  "
            f"reject {counts['reject-nontarget']:3}  todo {counts['todo']:3}"
        )


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true", help="fail if the JSON would change")
    parser.add_argument("--progress", action="store_true", help="print class and batch counts")
    args = parser.parse_args()

    inventory = load_inventory()
    document, missing = build(inventory)
    if missing:
        print("unclassified primitives (add a rule):", file=sys.stderr)
        for name in missing:
            print(f"  {name!r}", file=sys.stderr)
        return 1
    problems = alignment_problems(inventory, document) + diff_problems(document)
    if problems:
        print("aot-c coverage check failed:", file=sys.stderr)
        for problem in problems:
            print(f"  {problem}", file=sys.stderr)
        return 1
    text = render(document)
    if args.progress:
        print_progress(document)
        return 0
    if args.check:
        current = OUT.read_text(encoding="utf-8") if OUT.exists() else ""
        if current != text:
            print(
                "docs/generated/aot-c-coverage.json is stale. "
                "Run: python3 scripts/coverage/checks/gen_aot_c_coverage.py",
                file=sys.stderr,
            )
            return 1
        print(f"aot-c coverage OK ({document['count']} names)")
        return 0
    OUT.write_text(text, encoding="utf-8")
    print(f"wrote {OUT.relative_to(ROOT)} ({document['count']} names)")
    print_progress(document)
    return 0


if __name__ == "__main__":
    sys.exit(main())
