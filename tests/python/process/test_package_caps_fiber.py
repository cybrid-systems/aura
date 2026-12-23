"""Process checks for package-capability tracking under many fibers.

The case table is the runner contract. Issue numbers stay in the rows,
so this banner names no issue. AURA_PKG_FIBER_SCALE (default 1) multiplies
the churn work; the nightly TSan job runs these cases against build_tsan.
"""

from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import wait_utils

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tests" / "python"))

from _aura_harness import AURA_BIN  # noqa: E402

PROCESS_THEME = "package capability"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 240
CASES = (
    (
        5820,
        "a program without packages runs 4 fibers through require and closures",
        "PackageCapsFiber.test_no_packages_four_fibers",
    ),
    (
        5820,
        "a program without packages runs 32 fibers through require and closures",
        "PackageCapsFiber.test_no_packages_thirty_two_fibers",
    ),
    (
        5820,
        "the closure-churn fiber program from the pause regression completes",
        "PackageCapsFiber.test_churn_four_fibers",
    ),
    (
        5820,
        "a package calls back into the application inside each fiber",
        "PackageCapsFiber.test_package_callbacks_in_fibers",
    ),
    (
        5820,
        "a fiber inside a package does not change another fiber's capabilities",
        "PackageCapsFiber.test_package_frames_are_per_fiber",
    ),
)

_DROP = (
    "AURA_SANDBOX",
    "AURA_PRESET",
    "AURA_KEEP_GOING",
    "AURA_PATH",
    "AURA_MANIFEST_DUMP",
    "AURA_PKG_CATALOG",
    "AURA_PKG_OFFLINE",
    "AURA_PKG_FROZEN",
    "AURA_PKG_MIRROR",
    "AURA_PKG_PROJECT",
    "AURA_PKG_INDEX",
    "AURA_PACKAGE_DEPTH_LIMIT",
)

URL = "http://127.0.0.1:1"
SCALE = max(1, int(os.environ.get("AURA_PKG_FIBER_SCALE", "1") or "1"))


def aura_env(sandbox_off: bool) -> dict[str, str]:
    env = dict(os.environ)
    for key in _DROP:
        env.pop(key, None)
    if sandbox_off:
        env["AURA_SANDBOX"] = "off"
    return env


def run_file(cwd: Path, source: str) -> subprocess.CompletedProcess[str]:
    path = cwd / "main.aura"
    path.write_text(source, encoding="utf-8")
    return subprocess.run(
        [str(AURA_BIN), "--quiet", str(path)],
        cwd=cwd,
        capture_output=True,
        text=True,
        env=aura_env(True),
        timeout=wait_utils.scaled_timeout(180),
    )


def run_project(cwd: Path, args: list[str]) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [str(AURA_BIN), *args],
        cwd=cwd,
        capture_output=True,
        text=True,
        env=aura_env(False),
        timeout=wait_utils.scaled_timeout(180),
    )


def blob(proc: subprocess.CompletedProcess[str]) -> str:
    return proc.stdout + proc.stderr


def no_package_source(fibers: int) -> str:
    # The require is top-level: concurrent first require inside fibers is
    # #5827 (pre-existing, not package tracking). `while` is std/iter code,
    # so every fiber still runs std frames on its own package stack.
    return f"""(require "std/iter" all:)
(define (work k)
  (let ((acc 0) (i 0) (add (lambda (x) (+ x k))))
    (while (lambda () (< i 200)) (lambda ()
      (set! acc (add acc))
      (set! i (+ i 1))))
    acc))
(define fs (map (lambda (k) (fiber:spawn (lambda () (work k)))) (iota {fibers} 1)))
(display (apply + (map fiber:join fs)))
(newline)
"""


# #5803 reproduction, n scaled down for the fast tier.
def churn_source(n: int) -> str:
    return f"""(define (churn base n)
  (let loop ((i 0) (keep '()) (acc 0))
    (if (= i n)
        (let sum ((ks keep) (s 0)) (if (null? ks) (+ s acc) (sum (cdr ks) (+ s ((car ks))))))
        (let ((f (lambda () (+ base i))))
          (loop (+ i 1) (if (= 0 (modulo i 100)) (cons f keep) keep) (+ acc (- (f) base i)))))))
(define f1 (fiber:spawn (lambda () (churn 1000000 {n}))))
(define f2 (fiber:spawn (lambda () (churn 2000000 {n}))))
(define f3 (fiber:spawn (lambda () (churn 3000000 {n}))))
(define f4 (fiber:spawn (lambda () (churn 4000000 {n}))))
(define (walk n s) (if (> n 0) (begin (stats:get "gc-stats") (walk (- n 1) (+ s 1))) s))
(display (walk 300 0)) (newline)
(display (list (fiber:join f1) (fiber:join f2) (fiber:join f3) (fiber:join f4))) (newline)
"""


def churn_expect(n: int) -> str:
    kept = range(0, n, 100)
    sums = [sum(base + i for i in kept) for base in (1000000, 2000000, 3000000, 4000000)]
    return "(" + " ".join(str(s) for s in sums) + ")"


def write_project(root: Path, main: str, packages: dict[str, tuple[str, str]]) -> None:
    root.mkdir(parents=True, exist_ok=True)
    deps = "".join(f'{name} = {{ path = "vendor/{name}" }}\n' for name in packages)
    (root / "aura.toml").write_text(f'name = "app"\nentry = "main.aura"\n\n[dependencies]\n{deps}', encoding="utf-8")
    (root / "main.aura").write_text(main, encoding="utf-8")
    for name, (caps, mod) in packages.items():
        dest = root / "vendor" / name
        dest.mkdir(parents=True, exist_ok=True)
        line = f"capabilities = [{caps}]\n" if caps else ""
        (dest / "aura.toml").write_text(f'[package]\nname = "{name}"\nversion = "0.1.0"\n{line}', encoding="utf-8")
        (dest / "mod.aura").write_text(mod, encoding="utf-8")


class PackageCapsFiber(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def check_no_packages(self, fibers: int) -> None:
        ran = run_file(self.root, no_package_source(fibers))
        text = blob(ran)
        self.assertEqual(ran.returncode, 0, text)
        self.assertNotIn("too many packages", text)
        self.assertNotIn("package-depth-exceeded", text)
        self.assertEqual(ran.stdout, f"{200 * sum(range(1, fibers + 1))}\n")

    def test_no_packages_four_fibers(self) -> None:
        self.check_no_packages(4)

    def test_no_packages_thirty_two_fibers(self) -> None:
        self.check_no_packages(32)

    def test_churn_four_fibers(self) -> None:
        n = 6000 * SCALE
        ran = run_file(self.root, churn_source(n))
        text = blob(ran)
        self.assertEqual(ran.returncode, 0, text)
        self.assertNotIn("too many packages", text)
        self.assertEqual(ran.stdout, f"300\n{churn_expect(n)}\n")

    def test_package_callbacks_in_fibers(self) -> None:
        project = self.root / "callbacks"
        each = (
            "(export each-sum)\n(define (each-sum xs f)\n  (if (null? xs) 0 (+ (f (car xs)) (each-sum (cdr xs) f))))\n"
        )
        main = """(require "each/mod")
(define (job k)
  (each-sum (iota 50 1) (lambda (x) (+ k (each-sum (list x x) (lambda (y) y))))))
(define fs (map (lambda (k) (fiber:spawn (lambda () (job k)))) (iota 8 1)))
(display (map fiber:join fs))
(newline)
"""
        write_project(project, main, {"each": ("", each)})
        ran = run_project(project, ["run", "--quiet"])
        self.assertEqual(ran.returncode, 0, blob(ran))
        expect = [50 * k + 2 * sum(range(1, 51)) for k in range(1, 9)]
        self.assertEqual(ran.stdout, "(" + " ".join(map(str, expect)) + ")\n")

    def test_package_frames_are_per_fiber(self) -> None:
        # Fiber A parks inside package quiet (no network declared). The root
        # fiber then calls the network: it must reach the transport, not be
        # judged as quiet. A's own call is still refused for quiet.
        project = self.root / "isolation"
        quiet = f"""(export hold)
(require "std/net")
(define (hold entered release)
  (channel:send entered #t)
  (channel:recv release)
  (http-get "{URL}" 1))
"""
        main = f"""(require "quiet/mod")
(require "std/net")
(define entered (channel:create 1))
(define release (channel:create 1))
(define a (fiber:spawn (lambda () (hold entered release))))
(channel:recv entered)
(display "root: ")
(display (guard (e (#t e)) (http-get "{URL}" 1)))
(newline)
(channel:send release #t)
(display "fiber: ")
(display (guard (e (#t e)) (fiber:join a)))
(newline)
"""
        write_project(project, main, {"quiet": ('"fs"', quiet)})
        ran = run_project(project, ["run", "--quiet", "--preset", "dev", "--grant", "network"])
        text = blob(ran)
        root_line = next((line for line in text.splitlines() if line.startswith("root: ")), "")
        self.assertTrue(root_line, text)
        self.assertNotIn("by package", root_line, text)
        self.assertNotIn("effect-denied", root_line, text)
        self.assertIn("not declared by package quiet", text)


if __name__ == "__main__":
    unittest.main()
