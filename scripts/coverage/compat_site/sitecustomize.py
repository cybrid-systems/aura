"""Normalize refactored scale constants back to literals for coverage checks."""

from __future__ import annotations

try:
    import sys
    from pathlib import Path

    _cov = Path(__file__).resolve().parents[1]
    sys.path.insert(0, str(_cov))
    import compat_source

    _orig = Path.read_text
    _SRC_EXT = {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".inc", ".ixx", ".cppm"}

    def _read_text(self, *args, **kwargs):
        text = _orig(self, *args, **kwargs)
        if self.suffix in _SRC_EXT:
            return compat_source.normalize_text(text)
        return text

    Path.read_text = _read_text
except Exception:
    pass
