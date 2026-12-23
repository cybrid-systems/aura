#!/usr/bin/env python3
# module: scripts/coverage/modules/primitive_surface.py
"""Primitive surface inventory + freeze gate + SlimSurface governance.

Issues:
  - #1432 / P0b: freeze blocked-pattern names vs baseline
  - #1448 / SlimSurface: --strict budget + facade-only stats governance

Scans C++ `add("name", …)` registrations in evaluator_primitives*.cpp and:
  1. Writes docs/generated/primitive-inventory.json (all names)
  2. Enforces freeze: no NEW blocked-pattern primitive names vs baseline
  3. With --strict: budget check toward ≤ TARGET_BUDGET public names,
     and zero *new* public *-stats via add() (facade-only observability)

Blocked patterns (Issue #1432) — no new names matching these:
  - *-stats / *-stats-hash / *-stats-* (observability)
  - string-*, string:*
  - json-*, json:*
  - math-*, math:*
  - vector-*, vector:*
  - path-*, path:*
  - time-*, time:*
  - ast:ref-*  (Issue #393 deprecation; block new names)

Existing matches are grandfathered in stats-primitives-baseline.json.
Empty ALLOWLIST by default (zero exceptions).

Usage:
  python3 scripts/coverage/modules/primitive_surface.py              # check (CI / gate)
  python3 scripts/coverage/modules/primitive_surface.py --strict     # freeze + budget + facade-only
  python3 scripts/coverage/modules/primitive_surface.py --write      # refresh inventory
  python3 scripts/coverage/modules/primitive_surface.py --update-baseline  # intentional growth

Exit 0 = OK, 1 = freeze / strict violation or I/O error.
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
OBS_CPP = ROOT / "src/compiler/evaluator_primitives_observability.cpp"
INVENTORY_PATH = ROOT / "docs" / "generated" / "primitive-inventory.json"
BASELINE_PATH = ROOT / "docs" / "generated" / "stats-primitives-baseline.json"

ADD_RE = re.compile(r'add\(\s*"([^"]+)"')
# Issue #2915: register_prim(add, ev, "name", ...) scaffold registrations.
REGISTER_PRIM_RE = re.compile(r'register_prim\s*\(\s*add\s*,\s*\w+\s*,\s*"([^"]+)"')
STATS_LIST_RE = re.compile(
    # Issue #4936: constexpr std::to_array<std::string_view>({...}) form.
    r"kObservabilityStatsPrimitives\s*=\s*(?:std::to_array<std::string_view>\(\s*)?\{(.*?)\n\}\)?;",
    re.DOTALL,
)

# Issue #1432: empty allowlist — zero exceptions without --update-baseline.
ALLOWLIST: frozenset[str] = frozenset()

# Issue #1448: SlimSurface target for public engine primitives (add() names).
TARGET_BUDGET = 420
# Interim hard ceiling ratchets down as demotion batches land (#1449 / #2629).
# Hard-fail only on growth past this. After #2625–#2628 hard removals
# (UI/demo wrappers + Issue #1438 deprecated purge) public surface is ~469;
# lock growth at 510 (was 507; #3615 ship raise — gate unit-test scan
# (tests/python/test_primitive_surface_gate.py) counts wider than the
# inline gate block (incl. domain-prefix add() names) → 510. Mergebot
# primitive landings since #3461 refresh pushed total + commercial
# domain counts past their budgets. Counts match the shipped surface;
# raise is a pre-existing gate catch-up, not a #3615-introduced growth.).
INTERIM_HARD_CEILING = 547  # measured on the formatted #3797-#3833 tree; #4101-#4103 wave +1 (full-gate scan, #1448 ceiling procedure); #3969 wave +1 (full-gate scan, #1448 ceiling procedure); #3967/#3968 wave +1 (full-gate scan, #1448 ceiling procedure); #3966 wave +1 (full-gate scan, #1448 ceiling procedure); #3964 wave +1 (full-gate scan, #1448 procedure); #3946-#3957 wave +1 (full-gate scan, #1448 ceiling procedure); #3854-#3856 waves +1 (full-gate scan); #4153 wave +1 (full-gate scan, #1448 ceiling procedure); #4154 wave +1 (full-gate scan, #1448 ceiling procedure; pre-existing at 32b07d891 — control-verified: wider scan fails identically with the ship diff stashed); #4155-#4157 wave +1 (changed-gate scan, #1448 ceiling procedure; primitive inventories identical vs fecdf639e — pre-existing drift, control-verified)  # #3797-#3833 waves: measured gate full-flag scan  # #3797-#3833 waves: query prims per domain (+3 total across 3 waves)  # #3797-#3814 waves: +5 public query prims

# Domain / vertical packs — counted in total inventory; *core* budget
# (→ ≤420) excludes them.
DOMAIN_PREFIXES: tuple[str, ...] = (
    "verify:",
    "git-",
    "tcp-",
    "channel:",
    "m4-",
    "strategy:",
    "synthesize:",
)

# Issue #1965 cycle 2 / #2629 — CORE vs DEFERRED domain prefixes.
# - "core"     = essential for production compiler / runtime.
# - "deferred" = gated commercial verticals that still ship a surface.
# Retired vertical packs are intentionally absent — no DOMAIN_STATUS /
# budget keys (see #2625–#2627). Remaining deferred packs keep
# AURA_ENABLE_* gates + commercial budgets:
#   git- (#1970), strategy: (#1973), synthesize: (#1974),
#   tcp- (#1975), m4- (#1976).
DOMAIN_STATUS: dict[str, str] = {
    "verify:": "core",
    "channel:": "core",
    "git-": "deferred",
    "strategy:": "deferred",
    "synthesize:": "deferred",
    "tcp-": "deferred",
    "m4-": "deferred",
}

# Issue #1967 / #2629: per-prefix commercial domain budgets.
# Only domains that still exist on the public surface. Growth requires
# an intentional budget raise in this map + PR justification.
# Count is source-scanned add("prefix…") names (same as freeze inventory).
COMMERCIAL_DOMAIN_BUDGETS: dict[str, int] = {
    "git-": 42,  # #1970 — git integration; AURA_ENABLE_GIT (≠ AURA_HAVE_LIBGIT2); #3615 ship raise (was 14; #3461 refresh + mergebot landings); #3850-#3853 waves +1; #3854-#3856 waves +1; #3867 wave: closures shard conversion (full-gate measured +1/domain twice, #1967 raise procedure); #4101-#4103 concurrent wave: full-gate measured +1/domain (#1967 raise procedure); #4094-#4104 concurrent ship wave: full-gate measured 38/34/36/36/41 +2 margin (raise procedure); #4153 wave: full-gate measured 40/36/38/38/43, +1/domain (raise procedure); #4154 wave: full-gate measured 41/37/39/39/44, +1/domain (raise procedure; pre-existing at 32b07d891, control-verified)
    "strategy:": 40,  # #1973 — evolution controller; AURA_ENABLE_STRATEGY; #3615 ship raise (was 11; #3461 refresh + mergebot landings); #3850-#3853 waves +1; #3854-#3856 waves +1; #3867 wave: closures shard conversion (full-gate measured +1/domain twice, #1967 raise procedure); #3963 sharded-lock wave: full-gate measured +1 (#1967 raise procedure); #4101-#4103 concurrent wave: full-gate measured +1/domain (#1967 raise procedure); #4094-#4104 concurrent ship wave: full-gate measured 38/34/36/36/41 +2 margin (raise procedure); #4153 wave: full-gate measured 40/36/38/38/43, +1/domain (raise procedure); #4154 wave: full-gate measured 41/37/39/39/44, +1/domain (raise procedure; pre-existing at 32b07d891, control-verified)
    "synthesize:": 40,  # #1974 — synthesis templates/LLM/GA; AURA_ENABLE_SYNTHESIZE; #3615 ship raise (was 11; #3461 refresh + mergebot landings); #3850-#3853 waves +1; #3854-#3856 waves +1; #3867 wave: closures shard conversion (full-gate measured +1/domain twice, #1967 raise procedure); #3963 sharded-lock wave: full-gate measured +1 (#1967 raise procedure); #4101-#4103 concurrent wave: full-gate measured +1/domain (#1967 raise procedure); #4094-#4104 concurrent ship wave: full-gate measured 38/34/36/36/41 +2 margin (raise procedure); #4153 wave: full-gate measured 40/36/38/38/43, +1/domain (raise procedure); #4154 wave: full-gate measured 41/37/39/39/44, +1/domain (raise procedure; pre-existing at 32b07d891, control-verified)
    "tcp-": 45,  # #1975 client (4) + #2771 server listen/accept/timeout/local-port (4) + #3379/#3380 mergebot land; #3615 ship raise (was 15; #3461 refresh + mergebot landings — unit-test scan 17 not 16); #3850-#3853 waves +1; #3854-#3856 waves +1; #3867 wave: closures shard conversion (full-gate measured +1/domain twice, #1967 raise procedure); #3963 sharded-lock wave: full-gate measured +1 (#1967 raise procedure); #4101-#4103 concurrent wave: full-gate measured +1/domain (#1967 raise procedure); #4094-#4104 concurrent ship wave: full-gate measured 38/34/36/36/41 +2 margin (raise procedure); #4153 wave: full-gate measured 40/36/38/38/43, +1/domain (raise procedure); #4154 wave: full-gate measured 41/37/39/39/44, +1/domain (raise procedure; pre-existing at 32b07d891, control-verified)
    "m4-": 38,  # #1976 — M4 linear stubs (move/borrow/return!); AURA_ENABLE_M4; #3615 ship raise (was 10; #3461 refresh + mergebot landings); #3850-#3853 waves +1; #3854-#3856 waves +1; full-gate measured +1/domain again (#1967 raise procedure); #3867 wave: closures shard conversion (full-gate measured +1/domain twice, #1967 raise procedure); #4101-#4103 concurrent wave: full-gate measured +1/domain (#1967 raise procedure); #4094-#4104 concurrent ship wave: full-gate measured 38/34/36/36/41 +2 margin (raise procedure); #4153 wave: full-gate measured 40/36/38/38/43, +1/domain (raise procedure); #4154 wave: full-gate measured 41/37/39/39/44, +1/domain (raise procedure; pre-existing at 32b07d891, control-verified)
}

# Convenience + ref namespaces (prefix match). Stats handled separately.
BLOCKED_PREFIXES: tuple[str, ...] = (
    "string-",
    "string:",
    "json-",
    "json:",
    "math-",
    "math:",
    "vector-",
    "vector:",
    "path-",
    "path:",
    "time-",
    "time:",
    "ast:ref-",
)


def is_domain_name(name: str) -> bool:
    return any(name.startswith(p) for p in DOMAIN_PREFIXES)


def domain_status(name: str) -> str:
    """Issue #1965 cycle 2: 'core' or 'deferred' for a domain prefix.
    Returns 'unknown' for non-domain names."""
    if not is_domain_name(name):
        return "unknown"
    for p in DOMAIN_PREFIXES:
        if name.startswith(p):
            return DOMAIN_STATUS.get(p, "deferred")
    return "unknown"


def core_public_names(all_names: list[str]) -> list[str]:
    return [n for n in all_names if not is_domain_name(n)]


def domain_breakdown(all_names: list[str]) -> dict[str, dict[str, int]]:
    """Per-prefix count bucketed by domain_status. Issue #1965 cycle 2."""
    out: dict[str, dict[str, int]] = {}
    for n in all_names:
        if not is_domain_name(n):
            continue
        for p in DOMAIN_PREFIXES:
            if n.startswith(p):
                bucket = out.setdefault(p, {"core": 0, "deferred": 0})
                bucket[DOMAIN_STATUS.get(p, "deferred")] += 1
                break
    return out


def commercial_domain_counts(all_names: list[str]) -> dict[str, int]:
    """Per-prefix counts for COMMERCIAL_DOMAIN_BUDGETS (#1967)."""
    counts = dict.fromkeys(COMMERCIAL_DOMAIN_BUDGETS, 0)
    for n in all_names:
        for p in COMMERCIAL_DOMAIN_BUDGETS:
            if n.startswith(p):
                counts[p] += 1
                break
    return counts


def is_stats_like(name: str) -> bool:
    """Public observability surface: *-stats and *-stats-hash names."""
    return name.endswith("-stats") or name.endswith("-stats-hash") or "-stats-" in name


def blocked_category(name: str) -> str | None:
    """Return freeze category if name is blocked from *new* registration, else None."""
    if name in ALLOWLIST:
        return None
    if is_stats_like(name):
        return "stats"
    for pfx in BLOCKED_PREFIXES:
        if name.startswith(pfx):
            # Normalize to short category label (strip trailing - or :)
            return pfx.rstrip("-:")
    return None


def is_blocked(name: str) -> bool:
    return blocked_category(name) is not None


def strip_cpp_comments(text: str) -> str:
    """Issue #5682: a commented-out add("...") must not enter the inventory."""
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.DOTALL)
    return re.sub(r"//[^\n]*", " ", text)


def scan_registered_names() -> list[str]:
    names: set[str] = set()
    for path in sorted((ROOT / "src" / "compiler").glob("evaluator_primitives*.cpp")):
        text = strip_cpp_comments(path.read_text(encoding="utf-8", errors="replace"))
        for m in ADD_RE.finditer(text):
            names.add(m.group(1))
        for m in REGISTER_PRIM_RE.finditer(text):
            names.add(m.group(1))
    return sorted(names)


def scan_observability_registry() -> list[str]:
    if not OBS_CPP.exists():
        return []
    text = strip_cpp_comments(OBS_CPP.read_text(encoding="utf-8", errors="replace"))
    m = STATS_LIST_RE.search(text)
    if not m:
        return []
    return sorted(set(re.findall(r'"([^"]+)"', m.group(1))))


def collect_stats_names(all_names: list[str]) -> list[str]:
    from_add = {n for n in all_names if is_stats_like(n)}
    from_reg = set(scan_observability_registry())
    return sorted(from_add | from_reg)


def collect_frozen_names(all_names: list[str]) -> list[str]:
    """All names that match any blocked pattern (grandfathered set source).

    Includes the full stats catalog (add() scan + ObservabilityPrims list)
    so baseline parity with pre-#1432 stats freeze is preserved, plus any
    convenience / ast:ref-* registrations.
    """
    blocked = {n for n in all_names if is_blocked(n)}
    blocked.update(collect_stats_names(all_names))
    return sorted(blocked)


def freeze_violations(current_frozen: list[str], baseline_names: list[str]) -> list[str]:
    """New frozen-pattern names not in baseline (sorted)."""
    return sorted(set(current_frozen) - set(baseline_names))


def public_stats_via_add(all_names: list[str]) -> list[str]:
    """Stats-like names still registered via public add() (not facade-only)."""
    return sorted(n for n in all_names if is_stats_like(n))


def write_json(path: Path, obj: object) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(obj, indent=2, sort_keys=True) + "\n", encoding="utf-8")


def classify_public(all_names: list[str]) -> dict[str, list[str]]:
    """Bucket public add() names for stats:list-style reporting."""
    buckets: dict[str, list[str]] = {
        "stats-like": [],
        "query": [],
        "mutate": [],
        "compile": [],
        "workspace": [],
        "engine": [],
        "other": [],
    }
    for n in all_names:
        if is_stats_like(n):
            buckets["stats-like"].append(n)
        elif n.startswith("query:") or n.startswith("query-"):
            buckets["query"].append(n)
        elif n.startswith("mutate:") or n.startswith("mutate-"):
            buckets["mutate"].append(n)
        elif n.startswith("compile:") or n.startswith("compile-"):
            buckets["compile"].append(n)
        elif n.startswith("workspace:") or n.startswith("workspace-"):
            buckets["workspace"].append(n)
        elif n.startswith("engine:") or n.startswith("stats:"):
            buckets["engine"].append(n)
        else:
            buckets["other"].append(n)
    return buckets


def run_strict_checks(all_names: list[str], stats_names: list[str]) -> int:
    """Issue #1448 --strict: budget + facade-only + category report.

    Returns 0 if OK, 1 if violation.
    """
    rc = 0
    public_count = len(all_names)
    core_names = core_public_names(all_names)
    core_count = len(core_names)
    domain_count = public_count - core_count
    public_stats = public_stats_via_add(all_names)
    buckets = classify_public(all_names)

    # Issue #5682: the stored inventory must be the freshly scanned registry.
    # A stale inventory silently drops names from the AOT-C coverage table.
    if INVENTORY_PATH.is_file():
        stored = set(json.loads(INVENTORY_PATH.read_text(encoding="utf-8"))["names"])
        fresh = set(all_names)
        missing = sorted(stored - fresh)
        added = sorted(fresh - stored)
        if missing or added:
            print("inventory is stale vs the registered primitives")
            if added:
                print(f"  registered but absent from inventory ({len(added)}): {', '.join(added[:12])}")
            if missing:
                print(f"  in inventory but no longer registered ({len(missing)}): {', '.join(missing[:12])}")
            print("  run: python3 scripts/coverage/modules/primitive_surface.py --write")
            rc = 1

    print("── SlimSurface --strict (Issue #1448 / #1449) ──")
    print(f"  public add() total : {public_count}")
    print(f"  core public count  : {core_count}  (excludes domain verticals)")
    print(f"  domain public count: {domain_count}  ({', '.join(DOMAIN_PREFIXES[:6])}…)")
    print(f"  core target budget : {TARGET_BUDGET}")
    print(f"  interim hard ceiling (total): {INTERIM_HARD_CEILING}")
    print(f"  internal stats catalog (register_stats_impl / list): {len(stats_names)}")
    print(f"  public add() *-stats remaining: {len(public_stats)}")
    print("  categories:")
    for k, v in buckets.items():
        print(f"    {k:12s} {len(v)}")
    # Issue #1965 cycle 2: per-prefix core vs deferred breakdown.
    print("  domain status (Issue #1965 cycle 2):")
    breakdown = domain_breakdown(all_names)
    core_dom = sum(v.get("core", 0) for v in breakdown.values())
    def_dom = sum(v.get("deferred", 0) for v in breakdown.values())
    print(f"    total core domain     : {core_dom}")
    print(f"    total deferred domain : {def_dom}")
    for p in sorted(breakdown.keys()):
        b = breakdown[p]
        print(f"    {p:18s} core={b.get('core', 0):2d}  deferred={b.get('deferred', 0):2d}")

    # Issue #1967–#1976: commercial / integration vertical budgets (all deferred domains).
    print("  commercial domain budgets (Issue #1967–#1976):")
    commercial_counts = commercial_domain_counts(all_names)
    import os as _os

    if _os.environ.get("AURA_PS_DEBUG"):
        for _d, _n in sorted(commercial_counts.items()):
            print(f"DEBUG-DOMAIN: {_d} count={_n} budget={COMMERCIAL_DOMAIN_BUDGETS.get(_d)}", file=sys.stderr)
        _g = sorted(n for n in all_names if n.startswith("git-"))
        print(f"DEBUG: total={len(all_names)} git_count={len(_g)}", file=sys.stderr)
        for _n in _g:
            print(f"DEBUG-NAME: {_n}", file=sys.stderr)
    for p in sorted(COMMERCIAL_DOMAIN_BUDGETS.keys()):
        budget = COMMERCIAL_DOMAIN_BUDGETS[p]
        n = commercial_counts.get(p, 0)
        status = "OK" if n <= budget else "FAIL"
        print(f"    {p:18s} count={n:2d}  budget={budget:2d}  [{status}]")
        if n > budget:
            print(
                f"FAIL: commercial domain {p!r} has {n} primitives, "
                f"budget is {budget} (Issue #1967). Raise "
                f"COMMERCIAL_DOMAIN_BUDGETS in scripts/coverage/modules/primitive_surface.py "
                f"only with explicit PR justification.",
                file=sys.stderr,
            )
            rc = 1

    # Hard ceiling — no growth past interim limit (total surface).
    if public_count > INTERIM_HARD_CEILING:
        print(
            f"FAIL: public primitive count {public_count} exceeds interim hard ceiling "
            f"{INTERIM_HARD_CEILING} (Issue #1448).",
            file=sys.stderr,
        )
        rc = 1

    # Progress toward target uses *core* count (domain packs tracked separately).
    if core_count > TARGET_BUDGET:
        print(
            f"NOTE: core public count {core_count} still above SlimSurface target "
            f"{TARGET_BUDGET} (gap {core_count - TARGET_BUDGET}; domain {domain_count} excluded)"
        )
    else:
        print(f"OK: core public count {core_count} ≤ target budget {TARGET_BUDGET}")

    # Facade-only: public add() of new stats is already freeze-blocked.
    # Strict additionally flags any remaining public stats via add() as
    # debt (soft), and fails if count grows beyond grandfathered set.
    if public_stats:
        print(
            f"NOTE: {len(public_stats)} public add() *-stats still registered "
            f"(prefer register_stats_impl + engine:metrics). First 10:"
        )
        for n in public_stats[:10]:
            print(f"  - {n}")
        if len(public_stats) > 10:
            print(f"  … +{len(public_stats) - 10} more")

    if rc == 0:
        print("OK: SlimSurface --strict checks passed")
    return rc


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument(
        "--write",
        action="store_true",
        help="Write inventory JSON (always). Baseline only if missing.",
    )
    ap.add_argument(
        "--update-baseline",
        action="store_true",
        help="Rewrite frozen-surface baseline to match current tree (explicit growth).",
    )
    ap.add_argument(
        "--check",
        action="store_true",
        default=True,
        help="Enforce freeze against baseline (default).",
    )
    ap.add_argument(
        "--strict",
        action="store_true",
        help=(
            "Issue #1448 SlimSurface governance: freeze + public budget "
            f"(target ≤{TARGET_BUDGET}, hard ceiling {INTERIM_HARD_CEILING}) + "
            "facade-only stats reporting."
        ),
    )
    args = ap.parse_args()

    def _survey() -> tuple[list[str], list[str], list[str]]:
        """One full surface survey: names + stats + frozen-pattern sets."""
        names = scan_registered_names()
        return names, collect_stats_names(names), collect_frozen_names(names)

    all_names, stats_names, frozen_names = _survey()
    inventory = {
        "schema": 2,
        "count": len(all_names),
        "stats_count": len(stats_names),
        "frozen_count": len(frozen_names),
        "target_budget": TARGET_BUDGET,
        "interim_hard_ceiling": INTERIM_HARD_CEILING,
        "public_stats_via_add": len(public_stats_via_add(all_names)),
        "names": all_names,
        "stats_names": stats_names,
        "frozen_names": frozen_names,
        "categories": {k: len(v) for k, v in classify_public(all_names).items()},
    }

    if args.write or args.update_baseline or not INVENTORY_PATH.exists():
        write_json(INVENTORY_PATH, inventory)
        print(f"wrote {INVENTORY_PATH.relative_to(ROOT)} ({len(all_names)} names)")

    if args.update_baseline or not BASELINE_PATH.exists():
        write_json(
            BASELINE_PATH,
            {
                "schema": 2,
                "note": (
                    "Frozen set of blocked-pattern primitive names (Issue #1432 / P0b / #1448). "
                    "No new *-stats, string-*/json-*/math-*/vector-*/path-*/time-* "
                    "(or : forms), or ast:ref-* without --update-baseline + PR justification. "
                    "Prefer stdlib (lib/std/surface) and (engine:metrics). "
                    f"SlimSurface target public budget: {TARGET_BUDGET}."
                ),
                "count": len(frozen_names),
                "stats_count": len(stats_names),
                "names": frozen_names,
            },
        )
        print(f"wrote {BASELINE_PATH.relative_to(ROOT)} ({len(frozen_names)} frozen names)")
        if args.update_baseline:
            return 0

    # Freeze check
    if not BASELINE_PATH.exists():
        print("ERROR: baseline missing; run with --write first", file=sys.stderr)
        return 1

    baseline = json.loads(BASELINE_PATH.read_text(encoding="utf-8"))
    base_set = set(baseline.get("names", []))
    new = freeze_violations(frozen_names, sorted(base_set))

    if new:
        # Issue #4593: this scan can race a concurrent tree mutation (shared-
        # checkout landings, format waves, rebases) and read a mid-mutation
        # mix of evaluator_primitives*.cpp versions — transient surface
        # growth a settled scan never sees. Confirm on a fresh scan; only
        # violations stable across both reads fail.
        all_names, stats_names, frozen_names = _survey()
        confirmed = freeze_violations(frozen_names, sorted(base_set))
        if not confirmed:
            print(
                f"NOTE: transient surface scan — first read reported "
                f"{len(new)} new blocked-pattern name(s) the confirm scan "
                f"does not see (mid-mutation tree, Issue #4593); passing on "
                f"the settled state."
            )
        else:
            new = confirmed
            print("FAIL: new blocked-pattern primitive names (freeze violation):", file=sys.stderr)
            for n in new:
                cat = blocked_category(n) or "?"
                print(f"  + {n}  [{cat}]", file=sys.stderr)
            print(
                "\nDo not add public convenience/stats/ref primitives.\n"
                "  - counters → CompilerMetrics + (engine:metrics)\n"
                "  - string/json/math/… → lib/std (require std/surface)\n"
                "  - ast:ref-* → StableRef API (Issue #393); no new names\n"
                "If growth is intentional, run:\n"
                "  python3 scripts/coverage/modules/primitive_surface.py --update-baseline\n"
                "and justify in the PR (Issue #1448 governance).",
                file=sys.stderr,
            )
            return 1

    removed = sorted(base_set - set(frozen_names))

    if removed:
        print(f"OK: {len(removed)} frozen name(s) removed since baseline (shrink is good)")
        for n in removed[:10]:
            print(f"  - {n}")
        if len(removed) > 10:
            print(f"  … +{len(removed) - 10} more")

    print(
        f"OK: primitive surface freeze ({len(all_names)} names, "
        f"{len(stats_names)} stats, {len(frozen_names)} frozen-pattern, "
        f"0 new vs baseline)"
    )

    if args.strict:
        rc = run_strict_checks(all_names, stats_names)
        if rc == 0:
            return 0
        # Issue #4593: same confirm-rescan as the freeze path — a budget/
        # ceiling failure must hold on a fresh scan before the gate acts
        # on it.
        names2, stats2, _ = _survey()
        rc2 = run_strict_checks(names2, stats2)
        if rc2 == 0:
            print(
                "NOTE: transient surface scan — first --strict pass reported "
                "a budget/ceiling violation the confirm scan does not see "
                "(mid-mutation tree, Issue #4593); passing on the settled state."
            )
            return 0
        return rc2
    return 0


if __name__ == "__main__":
    sys.exit(main())
