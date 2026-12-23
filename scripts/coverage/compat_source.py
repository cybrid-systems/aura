#!/usr/bin/env python3
"""Coverage-check source view for refactored scale constants (#6151)."""

from __future__ import annotations

import re
from functools import lru_cache
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HEADER = ROOT / "src" / "core" / "scale_constants.hh"


@lru_cache(maxsize=1)
def _mapping() -> tuple[tuple[str, str], ...]:
    if not HEADER.is_file():
        return ()
    out: dict[str, str] = {}
    with open(HEADER, encoding="utf-8") as fh:
        header_text = fh.read()
    for m in re.finditer(r"inline constexpr (?:int|auto) (k\w+) = ([^;]+);", header_text):
        name, raw = m.group(1), m.group(2).strip()
        mval = re.fullmatch(r"(0[xX][0-9A-Fa-f]+|[0-9]+(?:'[0-9]+)*)(?:[uUlL]+)?", raw)
        if mval:
            out[name] = mval.group(1).replace("'", "")
    return tuple(sorted(out.items(), key=lambda kv: -len(kv[0])))


@lru_cache(maxsize=1)
def _rx() -> re.Pattern[str] | None:
    items = _mapping()
    if not items:
        return None
    alt = "|".join(re.escape(k) for k, _ in items)
    return re.compile(
        r"(?:(?:::)?(?:aura::scale::|aura::core::consts::scale::)?(?P<name>" + alt + r"))(?![A-Za-z0-9_])"
    )


def normalize_text(text: str) -> str:
    rx = _rx()
    if rx is None:
        return text
    vals = dict(_mapping())

    def sub(m: re.Match[str]) -> str:
        return vals.get(m.group("name"), m.group(0))

    return rx.sub(sub, text)
