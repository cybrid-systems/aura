"""Shared condition-wait and scalable-timeout helpers for Python tests (#6152)."""

from __future__ import annotations

import os
import time
from collections.abc import Callable

DEFAULT_TIMEOUT = 10.0
SHORT_TIMEOUT = 2.0
LONG_TIMEOUT = 30.0
POLL_INTERVAL = 0.01


def scaled_timeout(seconds):
    """Keep the historical timeout at normal scale; allow sanitizer/load widening."""
    scale_raw = os.environ.get("AURA_TEST_TIMEOUT_SCALE", "").strip()
    try:
        scale = float(scale_raw) if scale_raw else 1.0
    except ValueError:
        scale = 1.0
    if scale <= 1.0:
        return seconds
    scaled = seconds * scale
    return int(scaled) if isinstance(seconds, int) else scaled


def pause_for(seconds: float) -> None:
    """Short fixed pause for timeout-specific tests; prefer wait_until for conditions."""
    time.sleep(seconds)


def wait_until(
    predicate: Callable[[], bool], timeout: float = DEFAULT_TIMEOUT, interval: float = POLL_INTERVAL
) -> bool:
    """Poll a condition until true or deadline; returns the final predicate value."""
    deadline = time.monotonic() + timeout
    while True:
        if predicate():
            return True
        if time.monotonic() >= deadline:
            return False
        remaining = deadline - time.monotonic()
        time.sleep(min(interval, max(0.0, remaining)))


def wait_for(predicate: Callable[[], bool], timeout: float = DEFAULT_TIMEOUT, interval: float = POLL_INTERVAL) -> bool:
    return wait_until(predicate, timeout=timeout, interval=interval)


TIMEOUT_EIGHT = scaled_timeout(8)
TIMEOUT_THIRTY = scaled_timeout(30)
TIMEOUT_ONE_MIN = scaled_timeout(60)
TIMEOUT_ONE_MIN = scaled_timeout(60.0)
TIMEOUT_TWO_MIN = scaled_timeout(120)
TIMEOUT_THREE_MIN = scaled_timeout(180)
TIMEOUT_FIVE_MIN = scaled_timeout(300)
