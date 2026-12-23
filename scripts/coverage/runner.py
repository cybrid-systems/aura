#!/usr/bin/env python3
"""Declarative coverage runner (architecture Phase 1 + Phase 2).

Phase 1: grouped domain JSON manifests under scripts/coverage/manifests/<domain>.json.
Each manifest carries `entries`, one per historical issue, with structured
`issue` provenance (no issue-number file names or comment-text pins).
Phase 2: --changed selects only entries whose declared paths intersect
         the git diff against --base (default: origin/main...HEAD, with
         staged/unstaged worktree files included).

Usage:
  python3 scripts/coverage/runner.py --issue 2622
  python3 scripts/coverage/runner.py --all
  python3 scripts/coverage/runner.py --changed
  python3 scripts/coverage/runner.py --changed --base origin/main
  python3 scripts/coverage/runner.py --list
  python3 scripts/coverage/runner.py --index   # path → issues reverse map

Always-run safety net: if the diff touches the runner, manifests dir,
build.py gate wiring, or CMakeLists.txt, --changed expands to --all.

Policy: new issues add a manifest; reserve check_*.py for custom logic only.
"""

from __future__ import annotations

import argparse
import importlib.util
import json
import subprocess
import sys
from collections import defaultdict
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from compat_source import normalize_text  # noqa: E402

ROOT = Path(__file__).resolve().parents[2]
MANIFEST_DIR = Path(__file__).resolve().parent / "manifests"

# Brace-matched bodies. A manifest `symbol` searches that block, not a
# fixed character window (those rot when the body grows).
_scan_spec = importlib.util.spec_from_file_location(
    "coverage_source_scan",
    Path(__file__).resolve().parent / "checks" / "_source_scan.py",
)
_scan = importlib.util.module_from_spec(_scan_spec)
assert _scan_spec.loader is not None
_scan_spec.loader.exec_module(_scan)
source_block_after = _scan.source_block_after

# Gate wiring (Issue #5246): a manifest row may assert that a check is gated
# by the runner itself instead of pinning build.py text. The old 10k-line
# cmd_lint chain listed every check by name; discovery owns that now.
_wire_spec = importlib.util.spec_from_file_location(
    "coverage_wiring",
    Path(__file__).resolve().parent / "checks" / "_wiring.py",
)
_wiring = importlib.util.module_from_spec(_wire_spec)
assert _wire_spec.loader is not None
_wire_spec.loader.exec_module(_wiring)

# Diffing these paths forces a full manifest run under --changed.
ALWAYS_ALL_PREFIXES = (
    "scripts/coverage/",
    "build.py",
    "CMakeLists.txt",
)


def _read(rel: str) -> str:
    p = ROOT / rel
    if not p.is_file():
        return ""
    return normalize_text(p.read_text(encoding="utf-8", errors="replace"))


def _expand_query_peels(rel: str) -> list[str]:
    """Issue #2914: query registrations were peeled across evaluator_primitives_query*.cpp.

    Manifests/linters that still cite the historical single path must search
    all peels so schema/keys remain discoverable after the split.
    """
    if rel in (
        "src/compiler/evaluator_primitives_query.cpp",
        "src/compiler/evaluator_primitives_query*.cpp",
    ):
        base = ROOT / "src" / "compiler"
        return sorted(str(p.relative_to(ROOT)) for p in base.glob("evaluator_primitives_query*.cpp"))
    return [rel]


def _read_expanded(rel: str) -> str:
    parts = [_read(p) for p in _expand_query_peels(rel)]
    return "\n".join(parts)


def _haystack(check: dict) -> tuple[str, str]:
    """Return (label, text) for a check row.

    `symbol` limits the search to the brace-matched block that starts at
    the first occurrence. There is no character budget.
    """
    if "path" in check:
        rel = check["path"]
        expanded = _expand_query_peels(rel)
        label = rel if len(expanded) == 1 else f"{rel}(+{len(expanded) - 1} peels)"
        text = _read_expanded(rel)
    elif "paths" in check:
        paths = check["paths"]
        label = "+".join(paths)
        text = "".join(_read_expanded(p) for p in paths)
    else:
        return "", ""
    symbol = check.get("symbol")
    if not symbol:
        return label, text
    idx = text.find(symbol)
    if idx < 0:
        return f"{label} symbol {symbol!r}", ""
    body = source_block_after(text, idx)
    return f"{label}::{symbol}", body


def _as_needles(value: object) -> list[str]:
    if isinstance(value, str):
        return [value]
    if isinstance(value, list):
        return [n for n in value if isinstance(n, str)]
    return []


def _absent_needles(check: dict) -> list[str]:
    """Substrings that must not appear. Distinct from `forbid` (a path)."""
    out: list[str] = []
    for key in ("absent", "must_not_contain", "forbid_contains", "forbidden_substring"):
        out.extend(_as_needles(check.get(key)))
    return out


def run_manifest(data: dict) -> list[str]:
    fails: list[str] = []
    issue = data.get("issue", "?")
    for i, check in enumerate(data.get("checks", [])):
        ac = check.get("ac", f"row{i}")
        prefix = f"#{issue} {ac}"

        if "forbid" in check and "path" not in check and "paths" not in check:
            for rel in check["forbid"]:
                if (ROOT / rel).is_file():
                    fails.append(f"{prefix}: unexpected file {rel!r}")
            continue

        # Issue #5246: wiring rows. "wired" asserts a check script is gated
        # by run_checks.py discovery; "gated_manifest" asserts this issue's
        # manifest is still in the runner's set (not skipped). Both replace
        # the old "grep build.py for the linter name" rows.
        if "wired" in check and "path" not in check and "paths" not in check:
            for name in _as_needles(check.get("wired")):
                if not _wiring.is_wired(name):
                    fails.append(
                        f"{prefix}: {name!r} is not gated — no check script under "
                        "scripts/coverage/checks/ discovered by run_checks.py"
                    )
            continue

        if "gated_manifest" in check and "path" not in check and "paths" not in check:
            for issue_id in _as_needles(check.get("gated_manifest")):
                try:
                    n = int(issue_id)
                except ValueError:
                    fails.append(f"{prefix}: gated_manifest {issue_id!r} is not an issue id")
                    continue
                if n in _skip_ids():
                    fails.append(f"{prefix}: manifest #{n} is in manifest_skip.txt — the contract no longer runs")
            continue

        if "forbid_glob" in check and "path" not in check and "paths" not in check:
            for pattern in _as_needles(check.get("forbid_glob")):
                hits = sorted(p for p in ROOT.glob(pattern) if p.is_file())
                if hits:
                    shown = ", ".join(str(p.relative_to(ROOT)) for p in hits[:4])
                    fails.append(f"{prefix}: forbid_glob {pattern!r} matched {shown}")
            continue

        label, text = _haystack(check)
        if "path" in check or "paths" in check:
            for rel in [check["path"]] if "path" in check else list(check.get("paths", []) or []):
                p = ROOT / rel
                if not p.is_file():
                    fails.append(f"{prefix}: missing source {rel!r}")
                    continue
                if check.get("nonempty") and p.stat().st_size == 0:
                    fails.append(f"{prefix}: empty source {rel!r}")
        wants_text = bool(check.get("contains") or check.get("contains_any") or _absent_needles(check))
        if ("path" in check or "paths" in check) and not text and (check.get("contains") or check.get("contains_any")):
            fails.append(f"{prefix}: empty or missing source {label!r}")
            continue
        if wants_text and check.get("symbol") and not text:
            fails.append(f"{prefix}: no brace-matched body for {label}")
            continue

        # clang-format may split adjacent string literals across lines
        # (e.g. "mutation-hold-budget-" "reject-total"). Normalize by
        # stripping quotes + whitespace so agent-key needles still match.
        normalized = "".join(ch for ch in text if not ch.isspace() and ch != '"')

        def _needle_norm(n: str) -> str:
            return "".join(ch for ch in n if not ch.isspace() and ch != '"')

        for needle in check.get("contains", []):
            if needle not in text and needle not in normalized and _needle_norm(needle) not in normalized:
                fails.append(f"{prefix}: missing {needle!r} in {label}")

        any_needles = check.get("contains_any", [])
        if any_needles and not any(n in text or n in normalized or _needle_norm(n) in normalized for n in any_needles):
            fails.append(f"{prefix}: none of {any_needles!r} in {label}")

        for needle in _absent_needles(check):
            if needle in text:
                fails.append(f"{prefix}: forbidden substring {needle!r} in {label}")

    return fails


_ENTRY_CACHE: list[tuple[Path, dict]] | None = None


def iter_entries() -> list[tuple[Path, dict]]:
    """Return (manifest path, entry) pairs from grouped domain manifests."""
    global _ENTRY_CACHE
    if _ENTRY_CACHE is not None:
        return _ENTRY_CACHE
    out: list[tuple[Path, dict]] = []
    if MANIFEST_DIR.is_dir():
        for path in sorted(MANIFEST_DIR.glob("*.json")):
            try:
                data = json.loads(path.read_text(encoding="utf-8"))
            except (OSError, json.JSONDecodeError):
                continue
            if isinstance(data, dict) and isinstance(data.get("entries"), list):
                for entry in data["entries"]:
                    if isinstance(entry, dict) and "issue" in entry:
                        out.append((path, entry))
            elif isinstance(data, dict) and "issue" in data:
                out.append((path, data))
    _ENTRY_CACHE = out
    return out


def load_manifest(issue: int | str) -> dict:
    target = int(issue)
    for _path, entry in iter_entries():
        try:
            if int(entry.get("issue", -1)) == target:
                return entry
        except (TypeError, ValueError):
            continue
    raise FileNotFoundError(f"manifest entry not found: {issue}")


def run_issue(issue: int | str, *, silent: bool = False) -> int:
    try:
        data = load_manifest(issue)
    except (FileNotFoundError, ValueError, json.JSONDecodeError) as e:
        print(f"FAIL: {e}", file=sys.stderr)
        return 1
    fails = run_manifest(data)
    if fails:
        for f in fails:
            print(f"FAIL: {f}", file=sys.stderr)
        print(f"\n{len(fails)} contract row(s) failed (#{issue})", file=sys.stderr)
        return 1
    if not silent:
        ok = data.get("ok") or (f"OK: Issue #{data['issue']} {data.get('title', '')} — all AC rows satisfied")
        print(ok)
    return 0


def _skip_ids() -> set[int]:
    out: set[int] = set()
    for _path, entry in iter_entries():
        if entry.get("skip"):
            try:
                out.add(int(entry.get("issue")))
            except (TypeError, ValueError):
                continue
    return out


def list_manifests(*, include_skip: bool = False) -> list[int]:
    skip = set() if include_skip else _skip_ids()
    out: list[int] = []
    for _path, entry in iter_entries():
        if entry.get("skip"):
            continue
        try:
            n = int(entry.get("issue"))
        except (TypeError, ValueError):
            continue
        if n in skip:
            continue
        out.append(n)
    return sorted(out)


def manifest_paths(data: dict) -> set[str]:
    """All repo-relative paths declared by a manifest (contains + forbid)."""
    paths: set[str] = set()
    for check in data.get("checks", []):
        if "path" in check:
            paths.add(check["path"])
        for p in check.get("paths", []) or []:
            paths.add(p)
        for p in check.get("forbid", []) or []:
            paths.add(p)
    return paths


def build_path_index() -> dict[str, set[int]]:
    """Reverse map: path → set of issue ids that declare it."""
    index: dict[str, set[int]] = defaultdict(set)
    for issue in list_manifests():
        try:
            data = load_manifest(issue)
        except (FileNotFoundError, ValueError, json.JSONDecodeError):
            continue
        for p in manifest_paths(data):
            index[p].add(int(issue))
    return index


def _git_lines(args: list[str]) -> list[str]:
    try:
        r = subprocess.run(
            ["git", *args],
            cwd=ROOT,
            capture_output=True,
            text=True,
            check=False,
        )
    except FileNotFoundError:
        return []
    if r.returncode != 0:
        return []
    return [ln.strip() for ln in r.stdout.splitlines() if ln.strip()]


def changed_files(base: str) -> tuple[list[str], str | None]:
    """Return (changed paths, error_or_note).

    Collects:
      1) merge-base(base, HEAD)...HEAD
      2) staged (cached)
      3) unstaged worktree
    """
    # Resolve base; fall back to HEAD~1 / empty
    rev_list = _git_lines(["rev-parse", "--verify", base])
    if not rev_list:
        # No origin/main etc. — use empty tree vs HEAD for "all tracked at tip"
        note = f"base {base!r} unavailable; using staged+unstaged only"
        files: set[str] = set()
    else:
        note = None
        mb = _git_lines(["merge-base", base, "HEAD"])
        range_a = mb[0] if mb else base
        files = set(_git_lines(["diff", "--name-only", f"{range_a}...HEAD"]))

    files.update(_git_lines(["diff", "--name-only", "--cached"]))
    files.update(_git_lines(["diff", "--name-only"]))
    # Untracked files under src/scripts/tests can also affect contracts
    untracked = _git_lines(["ls-files", "--others", "--exclude-standard"])
    files.update(untracked)
    return sorted(files), note


def forces_all(changed: list[str]) -> bool:
    for f in changed:
        for pref in ALWAYS_ALL_PREFIXES:
            if f == pref.rstrip("/") or f.startswith(pref):
                return True
    return False


def select_issues_for_changed(changed: list[str]) -> tuple[list[int], str]:
    """Return (issue ids sorted, reason string)."""
    if forces_all(changed):
        return list_manifests(), "diff touches runner/manifests/build.py/CMakeLists → --all"

    index = build_path_index()
    selected: set[int] = set()
    for f in changed:
        # Exact path match
        if f in index:
            selected |= index[f]
            continue
        # Prefix: changed path under a declared directory (rare)
        for declared, issues in index.items():
            if f.startswith(declared.rstrip("/") + "/") or declared.startswith(f.rstrip("/") + "/"):
                selected |= issues

    return sorted(selected), f"{len(changed)} changed file(s) → {len(selected)} related issue(s)"


def run_many(ids: list[int], label: str) -> int:
    if not ids:
        print(f"OK: {label} — no related coverage manifests (skip)")
        return 0
    failed = 0
    for i, issue in enumerate(ids, 1):
        if run_issue(issue, silent=True) != 0:
            failed += 1
        elif i % 50 == 0 or i == len(ids):
            print(f"  … manifests {i}/{len(ids)}", flush=True)
    if failed:
        print(f"FAIL: {label} — {failed}/{len(ids)} coverage manifest(s) failed", file=sys.stderr)
        return 1
    print(f"OK: {label} — {len(ids)} coverage manifest(s) clean")
    return 0


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    g = ap.add_mutually_exclusive_group(required=True)
    g.add_argument("--issue", type=int, help="Run one issue manifest")
    g.add_argument("--all", action="store_true", help="Run all manifests")
    g.add_argument(
        "--changed",
        action="store_true",
        help="Run only manifests whose paths intersect the git diff (Phase 2)",
    )
    g.add_argument("--list", action="store_true", help="List available issue ids")
    g.add_argument(
        "--index",
        action="store_true",
        help="Print path → issues reverse index and exit",
    )
    ap.add_argument(
        "--base",
        default="origin/main",
        help="Git ref for --changed merge-base (default: origin/main)",
    )
    args = ap.parse_args(argv)

    if args.list:
        ids = list_manifests()
        print("coverage manifests:", ", ".join(str(i) for i in ids) if ids else "(none)")
        return 0

    if args.index:
        index = build_path_index()
        for path in sorted(index):
            issues = ",".join(str(i) for i in sorted(index[path]))
            print(f"{path}\t{issues}")
        print(f"# {len(index)} path(s), {len(list_manifests())} manifest(s)")
        return 0

    if args.issue is not None:
        return run_issue(args.issue)

    if args.changed:
        changed, note = changed_files(args.base)
        if note:
            print(f"note: {note}", file=sys.stderr)
        if not changed:
            print("OK: --changed — empty diff (skip all manifests)")
            return 0
        print(f"--changed base={args.base!r} files={len(changed)}")
        ids, reason = select_issues_for_changed(changed)
        print(f"  select: {reason}")
        if ids:
            print(f"  issues: {', '.join(f'#{i}' for i in ids)}")
        return run_many(ids, "--changed")

    # --all
    ids = list_manifests()
    if not ids:
        print("FAIL: no manifests in", MANIFEST_DIR, file=sys.stderr)
        return 1
    return run_many(ids, "--all")


if __name__ == "__main__":
    sys.exit(main())
