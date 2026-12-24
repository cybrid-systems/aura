#!/usr/bin/env python3
"""PGO training workloads for the Aura compiler/runtime (#6177).

Runs representative language workloads through the instrumented binary and
writes LLVM profraw files under .aura-pgo/profraw. ``--merge`` folds them
into .aura-pgo/aura.profdata with llvm-profdata.
"""

from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
PGO_DIR = ROOT / ".aura-pgo"

WORKLOADS: dict[str, str] = {
    "mixed": """\
(define (inc x) (+ x 1))
(define (apply1 f x) (f x))
(define acc 0)
(let loop ((i 0))
  (if (< i 4000)
      (begin (set! acc (+ acc (apply1 inc i))) (loop (+ i 1)))
      #f))
(define v (make-vector 256 0))
(vector-fill! v 7)
(define w (vector-copy v 10 200))
(display (+ acc (vector-ref w 0) (car (cons 1 2)))) (newline)
""",
    "fiber": """\
(define total 0)
(let loop ((i 0))
  (if (< i 16)
      (begin
        (set! total (+ total (fiber:join (fiber:spawn (lambda () (+ i 1))))))
        (loop (+ i 1)))
      #f))
(display total) (newline)
""",
    "compiler": """\
(define (tree n)
  (if (= n 0) 0 (+ n (tree (- n 1)))))
(define (clos x) (lambda (y) (+ x y)))
(display ((clos 10) (tree 40))) (newline)
""",
}


def _find_profdata() -> str:
    for name in ("llvm-profdata", "llvm-profdata-23", "llvm-profdata-20"):
        found = shutil.which(name)
        if found:
            return found
    return "llvm-profdata"


def _merge_profraw() -> int:
    files = sorted((PGO_DIR / "profraw").glob("*.profraw"))
    if not files:
        print("pgo_train: no profraw files to merge")
        return 1
    output = PGO_DIR / "aura.profdata"
    cmd = [_find_profdata(), "merge", "-output", str(output), *[str(p) for p in files]]
    result = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
    if result.returncode != 0:
        print(result.stderr[:400])
        return result.returncode
    print(f"pgo_train: merged {len(files)} profraw -> {output}")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="Aura PGO training")
    parser.add_argument("--suite", default="mixed")
    parser.add_argument("--iterations", type=int, default=3)
    parser.add_argument("--merge", action="store_true")
    parser.add_argument("--aura-bin", default=os.environ.get("AURA_BIN", str(ROOT / "build" / "aura")))
    args = parser.parse_args()
    aura = Path(args.aura_bin)
    if not aura.exists():
        print(f"pgo_train: aura binary not found: {aura}")
        return 1
    (PGO_DIR / "profraw").mkdir(parents=True, exist_ok=True)
    selected = [args.suite] if args.suite in WORKLOADS else list(WORKLOADS)
    env = dict(os.environ)
    env["AURA_SANDBOX"] = "off"
    env["LLVM_PROFILE_FILE"] = str(PGO_DIR / "profraw" / "train-%p-%m.profraw")
    with tempfile.TemporaryDirectory(prefix="aura-pgo-train-") as td:
        for name in selected:
            path = Path(td) / f"{name}.aura"
            path.write_text(WORKLOADS[name], encoding="utf-8")
            for iteration in range(max(1, args.iterations)):
                result = subprocess.run(
                    [str(aura), "--quiet", "--preset", "dev", str(path)],
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=120,
                )
                if result.returncode != 0:
                    print(f"pgo_train: workload {name} iter {iteration} failed rc={result.returncode}")
                    print(result.stderr[-800:])
                    return result.returncode
    if args.merge:
        return _merge_profraw()
    return 0


if __name__ == "__main__":
    sys.exit(main())
