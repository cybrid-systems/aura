#!/usr/bin/env python3
"""Cross-mode consistency gate (#4908): one program, one result.

Every program in tests/cross_mode/*.aura runs under
{default, AURA_PIPELINE_STRICT=0, force-soa} x {direct, --load} with
AURA_SANDBOX=off. stdout, the exit code and the first error's line:col must
match the default/direct face; any difference fails with a diff. Intended
differences go in tests/cross_mode/allowlist.txt.

The corpus holds the minimal repros of #4899 #4901 #4903 #4904 (the mode
splits found by the starter kits). Set AURA_STARTER_KITS=<aura-starter-kits
checkout> to also run kits/evolve-strategy (KIT_STEPS, default 20) and compare
its summary.json across the same faces.

`python3 tests/python/process/xmode_corpus.py --three-way` (#5550) also
compares default/direct with `--ir` and with `--emit-c` compiled by cc.
A located compile refusal is rejected, not a failure.
"""

from __future__ import annotations

import difflib
import fnmatch
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import wait_utils

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tests" / "python"))

from _aura_harness import AURA_BIN  # noqa: E402

CORPUS = ROOT / "tests" / "cross_mode"
STRICTS = {"default": None, "strict0": "0", "force-soa": "force-soa"}
FACES = [(s, d) for s in STRICTS for d in ("direct", "load")]
BASE = ("default", "direct")
LOC = re.compile(r"error: (?:[^\s:]+\.aura):(\d+):(\d+):")


def _allowlist() -> list[tuple[str, str, str]]:
    out = []
    for line in (CORPUS / "allowlist.txt").read_text().splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        prog, face, field = line.split()[:3]
        out.append((prog, face, field))
    return out


def _allowed(allow, prog: str, face: str, field: str) -> bool:
    return any(
        fnmatch.fnmatch(prog, p) and fnmatch.fnmatch(face, f) and fnmatch.fnmatch(field, fl) for p, f, fl in allow
    )


def _env(strict: str | None) -> dict[str, str]:
    env = dict(os.environ)
    # The default Restricted face ignores AURA_SANDBOX=off; the corpus is a
    # development comparison, so select the ci preset explicitly (mutate /
    # read / write:out) instead of the removed sandbox-off default.
    env.pop("AURA_SANDBOX", None)
    env.setdefault("AURA_PRESET", "ci")
    for k in ("AURA_PIPELINE_STRICT", "AURA_KEEP_GOING"):
        env.pop(k, None)
    if strict is not None:
        env["AURA_PIPELINE_STRICT"] = strict
    return env


def _run(path: Path, strict: str | None, mode: str) -> dict[str, str]:
    # --quiet drops the preset caps banner, which is not program output.
    if mode == "load":
        argv = [str(AURA_BIN), "--quiet", "--load", str(path)]
    elif mode == "ir":
        argv = [str(AURA_BIN), "--quiet", "--ir", str(path)]
    else:
        argv = [str(AURA_BIN), "--quiet", str(path)]
    p = subprocess.run(
        argv,
        capture_output=True,
        text=True,
        env=_env(strict),
        timeout=wait_utils.scaled_timeout(120),
        stdin=subprocess.DEVNULL,
        cwd=path.parent,
    )
    m = LOC.search(p.stderr or "")
    return {
        "stdout": p.stdout or "",
        "rc": str(p.returncode),
        "loc": f"{m.group(1)}:{m.group(2)}" if m else "-",
        "stderr": p.stderr or "",
        "status": "ran",
    }


def _diff(prog: str, face: str, field: str, base: str, got: str) -> str:
    d = difflib.unified_diff(
        base.splitlines(keepends=True),
        got.splitlines(keepends=True),
        fromfile=f"{prog} default/direct {field}",
        tofile=f"{prog} {face} {field}",
    )
    return "".join(d) or f"{field}: {base!r} != {got!r}\n"


# Issue #5550: interpreter / --ir / AOT-C. A located compile refusal is
# "rejected". An allowlisted field is not a failure. Anything else that
# disagrees with default/direct is a diff.
THREE_EXTRA = (
    ROOT / "tests" / "fixtures" / "basic_add.aura",
    ROOT / "tests" / "regression" / "if_no_else.aura",
    ROOT / "tests" / "regression" / "div_zero_ub.aura",
    ROOT / "tests" / "suite" / "int_float_arith.aura",
)
THREE_FIELDS = ("stdout", "rc", "loc")


def _three_programs() -> list[Path]:
    found = sorted(CORPUS.glob("*.aura"))
    found += sorted((CORPUS / "three_way").glob("*.aura"))
    found += [path for path in THREE_EXTRA if path.is_file()]
    return found


def _cc_bin() -> str:
    return os.environ.get("AURA_CC") or shutil.which("cc") or shutil.which("gcc") or "cc"


def _c_extra() -> list[str]:
    """Flags for one matrix cell. Empty keeps the emitted header's defaults."""
    raw = os.environ.get("AURA_C_FLAGS", "").strip()
    return raw.split() if raw else []


def _cc_argv(out_c: str, out_b: str) -> list[str]:
    """Link the emitted TU with libaura_rt. The image calls that C ABI."""
    runtime = sorted(str(path) for path in (ROOT / "lib" / "rt").glob("*.c"))
    return [
        _cc_bin(),
        *_c_extra(),
        "-std=c17",
        "-pedantic",
        "-Wall",
        "-Werror",
        "-fPIC",
        "-I",
        str(ROOT / "lib" / "rt"),
        str(out_c),
        *runtime,
        "-lm",
        "-o",
        str(out_b),
    ]


def _archive_three_way(name: str, got: dict[str, str], detail: str) -> None:
    """On a diff, keep the generated C and the diff for the CI artifact."""
    dest = os.environ.get("AURA_THREE_WAY_DIR")
    if not dest:
        return
    root = Path(dest)
    root.mkdir(parents=True, exist_ok=True)
    safe = name.replace("/", "_")
    source = got.get("source") or ""
    if source:
        (root / f"{safe}.c").write_text(source)
    (root / f"{safe}.diff").write_text(detail)


def _emit_c_run(
    path: Path,
    env: dict[str, str],
    keep_source: bool,
    extra_args: tuple[str, ...] = (),
) -> dict[str, str]:
    """Issue #5569/#5570: emit C under a caller-controlled environment and run it."""
    with tempfile.TemporaryDirectory(prefix="aura-aot-spec-") as td:
        out_c = str(Path(td) / "out.c")
        out_b = str(Path(td) / "out")
        emitted = subprocess.run(
            [str(AURA_BIN), "--emit-c", *extra_args, str(path), out_c],
            capture_output=True,
            text=True,
            env=env,
            timeout=wait_utils.scaled_timeout(120),
            stdin=subprocess.DEVNULL,
        )
        source = ""
        if Path(out_c).is_file() and keep_source:
            source = Path(out_c).read_text()
        if emitted.returncode != 0 or not Path(out_c).is_file():
            return {
                "stdout": "",
                "rc": "-",
                "loc": "-",
                "stderr": emitted.stderr or "",
                "status": "rejected",
                "source": source,
                "emit_stderr": emitted.stderr or "",
            }
        compiled = subprocess.run(
            _cc_argv(out_c, out_b), capture_output=True, text=True, timeout=wait_utils.scaled_timeout(120)
        )
        if compiled.returncode != 0:
            return {
                "stdout": "",
                "rc": "-",
                "loc": "-",
                "stderr": (compiled.stderr or "")[-800:],
                "status": "cc-fail",
                "source": source,
            }
        ran = subprocess.run([out_b], capture_output=True, text=True, env=env, timeout=wait_utils.scaled_timeout(60))
        return {
            "stdout": ran.stdout or "",
            "rc": str(ran.returncode),
            "loc": "-",
            "stderr": ran.stderr or "",
            "status": "ran",
            "source": source,
            "emit_stderr": emitted.stderr or "",
        }


def _run_aot_c(path: Path) -> dict[str, str]:
    """Compile one program with --emit-c and run the linked image."""
    with tempfile.TemporaryDirectory(prefix="aura-aot-c-") as td:
        out_c = str(Path(td) / "out.c")
        out_b = str(Path(td) / "out")
        emitted = subprocess.run(
            [str(AURA_BIN), "--emit-c", str(path), out_c],
            capture_output=True,
            text=True,
            env=_env(None),
            timeout=wait_utils.scaled_timeout(120),
            stdin=subprocess.DEVNULL,
            # Same working directory as the interpreter face, so lib/std
            # resolves. A file-directory cwd hides the repo stdlib.
        )
        err = emitted.stderr or ""
        wrote = Path(out_c).is_file()
        source = Path(out_c).read_text() if wrote and os.environ.get("AURA_THREE_WAY_DIR") else ""
        if emitted.returncode != 0 or not wrote:
            match = LOC.search(err)
            return {
                "stdout": "",
                "rc": "-",
                "loc": f"{match.group(1)}:{match.group(2)}" if match else "-",
                "stderr": err,
                "status": "rejected" if match else "unlocated",
                "source": source,
            }
        compiled = subprocess.run(
            _cc_argv(out_c, out_b),
            capture_output=True,
            text=True,
            timeout=wait_utils.scaled_timeout(120),
        )
        if compiled.returncode != 0:
            return {
                "stdout": "",
                "rc": "-",
                "loc": "-",
                "stderr": (compiled.stderr or "")[-800:],
                "status": "cc-fail",
                "source": source,
            }
        ran = subprocess.run(
            [out_b], capture_output=True, text=True, env=_env(None), timeout=wait_utils.scaled_timeout(60)
        )
        match = LOC.search(ran.stderr or "")
        return {
            "stdout": ran.stdout or "",
            "rc": str(ran.returncode),
            "loc": f"{match.group(1)}:{match.group(2)}" if match else "-",
            "stderr": ran.stderr or "",
            "status": "ran",
            "source": source,
        }


def _judge(prog: str, face: str, base: dict[str, str], got: dict[str, str], allow) -> tuple[str, str]:
    """Classify one face against the interpreter. Returns status, detail."""
    if got.get("status") == "rejected" and got.get("loc", "-") != "-":
        return "rejected", got["loc"]
    if got.get("status") != "ran":
        detail = got.get("status", "missing") + "\n" + (got.get("stderr") or "")[-600:]
        return "diff", detail
    parts = []
    covered = []
    for field in THREE_FIELDS:
        if got[field] == base[field]:
            continue
        if _allowed(allow, prog, face, field):
            covered.append(field)
            continue
        parts.append(_diff(prog, face, field, base[field], got[field]) + (got.get("stderr") or "")[-400:])
    if parts:
        return "diff", "".join(parts)
    if covered:
        return "allow", ",".join(covered)
    return "same", ""


def three_way_report(programs: list[Path] | None = None) -> tuple[list[str], list[str]]:
    """Run interpreter / --ir / AOT-C. Returns report lines and diff texts."""
    allow = _allowlist()
    lines: list[str] = []
    failures: list[str] = []
    counts = {"same": 0, "rejected": 0, "allow": 0, "diff": 0}
    for prog in programs if programs is not None else _three_programs():
        base = _run(prog, None, "direct")
        faces = {"ir": _run(prog, None, "ir"), "aot-c": _run_aot_c(prog)}
        worst = "same"
        rank = {"same": 0, "allow": 1, "rejected": 2, "diff": 3}
        notes: list[str] = []
        for face, got in faces.items():
            status, detail = _judge(prog.name, face, base, got, allow)
            if rank[status] > rank[worst]:
                worst = status
            if status == "diff":
                failures.append(f"{prog.name} {face}\n{detail}")
                _archive_three_way(prog.name, got, detail)
                notes.append(face)
            elif status == "rejected":
                notes.append(f"{face} rejected {detail}")
            elif status == "allow":
                notes.append(f"{face}:{detail}")
        counts[worst] += 1
        suffix = (" " + " ".join(notes)) if notes else ""
        lines.append(f"{worst} {prog.name}{suffix}")
    lines.append("three-way: {same} same, {rejected} rejected, {allow} allow, {diff} diff".format(**counts))
    return lines, failures


class CrossModeConsistency(unittest.TestCase):
    def test_corpus_one_result_every_face(self) -> None:
        allow = _allowlist()
        progs = sorted(CORPUS.glob("*.aura"))
        self.assertGreater(len(progs), 0)
        failures = []
        for prog in progs:
            res = {(s, d): _run(prog, STRICTS[s], d) for s, d in FACES}
            base = res[BASE]
            for (s, d), r in res.items():
                face = f"{s}/{d}"
                for field in ("stdout", "rc", "loc"):
                    if r[field] != base[field] and not _allowed(allow, prog.name, face, field):
                        failures.append(_diff(prog.name, face, field, base[field], r[field]) + r["stderr"][-600:])
        self.assertEqual(failures, [], "\n".join(failures))

    def test_inline_closure_elimination(self) -> None:
        """#5571: a non-escaping lambda loses MakeClosure; an escaping one keeps it."""
        plain = "(display (let ((f (lambda (x) (+ x 1)))) (f 2)))"
        escaping = "(define (make) (lambda (x) (+ x 1)))\n(display ((make) 2))\n"
        with tempfile.TemporaryDirectory(prefix="aura-inline-") as td:
            p1 = Path(td) / "plain.aura"
            p2 = Path(td) / "escape.aura"
            p1.write_text(plain)
            p2.write_text(escaping)
            base = _run(p1, None, "direct")
            self.assertEqual(base["stdout"].strip(), "3", base["stderr"][-400:])

            on = _emit_c_run(p1, _env(None), keep_source=True)
            self.assertEqual(on["status"], "ran", on["stderr"][-800:])
            self.assertEqual(on["stdout"], base["stdout"])

            off_env = _env(None)
            off_env["AURA_INLINE"] = "0"
            off = _emit_c_run(p1, off_env, keep_source=True)
            self.assertEqual(off["status"], "ran", off["stderr"][-800:])
            self.assertEqual(off["stdout"], base["stdout"])

            # #5735 emits a NoEscape MakeClosure as aura_c_sclosure_new.
            # The runtime prelude's aura_c_make_closure helpers stay in both
            # translations, so that name alone no longer moves.
            def closure_sites(source: str) -> int:
                return source.count("aura_c_make_closure(") + source.count("aura_c_sclosure_new(")

            emitted_on = closure_sites(on["source"])
            emitted_off = closure_sites(off["source"])
            self.assertLess(emitted_on, emitted_off, (emitted_on, emitted_off))

            escaped = _emit_c_run(p2, _env(None), keep_source=True)
            self.assertEqual(escaped["status"], "ran", escaped["stderr"][-800:])
            self.assertEqual(escaped["stdout"], base["stdout"])
            self.assertGreater(closure_sites(escaped["source"]), emitted_on)

            jit = subprocess.run(
                [str(AURA_BIN), "--jit", str(p1)],
                capture_output=True,
                text=True,
                env=_env(None),
                timeout=wait_utils.scaled_timeout(120),
                stdin=subprocess.DEVNULL,
            )
            self.assertEqual(jit.returncode, 0, jit.stderr[-800:])
            self.assertEqual(jit.stdout.strip(), "3")

    def test_specialization_faces_agree(self) -> None:
        """#5573: every specialization face agrees with the interpreter."""
        source = """
(define (add (: x Int) (: y Int)) (+ x y))
(define (run (: n Int))
  (let loop ((i 0) (acc 0))
    (if (= i n) acc (loop (+ i 1) (add acc i)))))
(define (make (: k Int)) (lambda (x) (+ x k)))
(define (local (: k Int)) (let ((f (lambda (x) (+ x k)))) (f 1)))
(define (poly x) (+ x 1))
(display (run 100)) (newline)
(display ((make 5) 1)) (newline)
(display (local 7)) (newline)
(display (poly 1)) (newline)
(display (poly 1.5)) (newline)
"""
        with tempfile.TemporaryDirectory(prefix="aura-spec-faces-") as td:
            path = Path(td) / "faces.aura"
            prof = Path(td) / "faces.profile"
            path.write_text(source)
            base = _run(path, None, "direct")
            self.assertEqual(base["rc"], "0", base["stderr"][-400:])
            faces: list[tuple[str, dict[str, str]]] = [("ir", _run(path, None, "ir"))]
            for name, flags in (
                ("jit", {}),
                ("jit-generic", {"AURA_JIT_FORCE_GENERIC": "1"}),
                # Level 2 deopts every native entry before a body runs
                # ("force deopt everywhere"). Level 1 forces mid-body
                # GuardShape exits instead, where a guarded call is
                # resumed at its call instruction and replays that call's
                # side effects (a separate #4600 resume limitation).
                ("jit-deopt", {"AURA_JIT_FORCE_GUARD_DEOPT": "2"}),
                ("jit-forced-spec", {"AURA_JIT_FORCE_SPECIALIZE": "1"}),
            ):
                env = _env(None)
                env.update(flags)
                ran = subprocess.run(
                    [str(AURA_BIN), "--jit", str(path)],
                    capture_output=True,
                    text=True,
                    env=env,
                    timeout=wait_utils.scaled_timeout(120),
                    stdin=subprocess.DEVNULL,
                )
                faces.append((name, {"stdout": ran.stdout, "rc": str(ran.returncode), "stderr": ran.stderr}))

            generic_env = _env(None)
            generic_env["AURA_AOT_C_SPECIALIZE"] = "0"
            faces.append(("aot-generic", _emit_c_run(path, generic_env, keep_source=True)))

            spec = _emit_c_run(path, _env(None), keep_source=True)
            faces.append(("aot-static", spec))
            self.assertIn("static-specialized", spec["source"])

            profiled = subprocess.run(
                [str(AURA_BIN), "--jit", "--profile-out", str(prof), str(path)],
                capture_output=True,
                text=True,
                env=_env(None),
                timeout=wait_utils.scaled_timeout(120),
                stdin=subprocess.DEVNULL,
            )
            self.assertEqual(profiled.returncode, 0, profiled.stderr[-400:])
            self.assertIn("aura-profile 1", prof.read_text())
            pgo = _emit_c_run(path, _env(None), keep_source=True, extra_args=("--profile", str(prof)))
            faces.append(("aot-pgo", pgo))
            self.assertIn("profile-hot", pgo["source"])

            stale = Path(td) / "faces-stale.aura"
            stale.write_text(source + "\n;; stale profile source\n")
            stale_run = _emit_c_run(stale, _env(None), keep_source=True, extra_args=("--profile", str(prof)))
            faces.append(("aot-pgo-stale", stale_run))
            self.assertIn("source hash mismatch", stale_run["emit_stderr"])

            failures: list[str] = []
            for name, got in faces:
                if got["stdout"] != base["stdout"] or got["rc"] != base["rc"]:
                    failures.append(
                        f"{name}: rc {got['rc']} != {base['rc']} "
                        f"stdout {got['stdout']!r} != {base['stdout']!r} "
                        f"(stderr: {got['stderr'][-400:]})"
                    )
            print(f"\nspecialization faces: {len(faces) - len(failures)} same, {len(failures)} diff")
            self.assertEqual(failures, [], "\n".join(failures))

            # Injecting a wrong specialization must turn the gate red: the
            # specialized Int body's iadd becomes isub.
            injected = spec["source"]
            self.assertIn("aura_c_iadd(n_", injected)
            # Patch call sites only; the definition keeps its name so the
            # injected image still builds (iadd then unused -> silence it).
            injected = injected.replace("aura_c_iadd(n_", "aura_c_isub(n_")
            out_c = Path(td) / "injected.c"
            out_b = Path(td) / "injected"
            out_c.write_text(injected)
            argv = _cc_argv(str(out_c), str(out_b))
            argv.append("-Wno-unused-function")
            compiled = subprocess.run(argv, capture_output=True, text=True, timeout=wait_utils.scaled_timeout(120))
            self.assertEqual(compiled.returncode, 0, compiled.stderr[-400:])
            ran = subprocess.run([str(out_b)], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60))
            self.assertNotEqual(ran.stdout, base["stdout"])

    def test_pgo_profile_gates_aot_c(self) -> None:
        """#5570: a matching profile selects hot functions; stale is ignored."""
        source = """
(define (add (: x Int) (: y Int)) (+ x y))
(define (run (: n Int))
  (let loop ((i 0) (acc 0))
    (if (= i n) acc (loop (+ i 1) (add acc i)))))
(display (run 100))
"""
        with tempfile.TemporaryDirectory(prefix="aura-pgo-") as td:
            prog = Path(td) / "pgo.aura"
            prof = Path(td) / "pgo.profile"
            prog.write_text(source)
            env = _env(None)
            jit = subprocess.run(
                [str(AURA_BIN), "--jit", "--profile-out", str(prof), str(prog)],
                capture_output=True,
                text=True,
                env=env,
                timeout=wait_utils.scaled_timeout(120),
                stdin=subprocess.DEVNULL,
            )
            self.assertEqual(jit.returncode, 0, jit.stderr[-800:])
            self.assertEqual(jit.stdout.strip(), "4950")
            profile_text = prof.read_text()
            self.assertIn("aura-profile 1", profile_text)
            self.assertIn("fn add ", profile_text)

            base = _run(prog, None, "direct")
            self.assertEqual(base["stdout"].strip(), "4950", base["stderr"][-400:])

            hot = _emit_c_run(prog, env, keep_source=True, extra_args=("--profile", str(prof)))
            self.assertEqual(hot["status"], "ran", hot["stderr"][-800:])
            self.assertEqual(hot["stdout"], base["stdout"])
            self.assertIn("profile-hot", hot["source"])

            plain = _emit_c_run(prog, env, keep_source=True)
            self.assertEqual(plain["status"], "ran", plain["stderr"][-800:])
            self.assertIn("static-specialized", plain["source"])
            self.assertNotIn("profile-hot", plain["source"])

            stale_prog = Path(td) / "pgo-stale.aura"
            stale_prog.write_text(source + "\n;; stale profile source\n")
            stale = _emit_c_run(stale_prog, env, keep_source=True, extra_args=("--profile", str(prof)))
            self.assertEqual(stale["status"], "ran", stale["stderr"][-800:])
            self.assertEqual(stale["stdout"], base["stdout"])
            self.assertIn("source hash mismatch", stale["emit_stderr"])
            self.assertNotIn("profile-hot", stale["source"])

    def test_aot_c_static_specialization(self) -> None:
        """#5569: proven Int/Float/Bool functions get native C locals."""
        source = """
(define (add (: x Int) (: y Int)) (+ x y))
(define (run (: n Int))
  (let loop ((i 0) (acc 0))
    (if (= i n) acc (loop (+ i 1) (add acc i)))))
(define (f) (+ 1.5 2.25))
(define (b) #t)
(define (dyn x) (+ x 1))
(display (run 100)) (newline)
(display (f)) (newline)
(display (b)) (newline)
(display (dyn 41))
"""
        with tempfile.TemporaryDirectory(prefix="aura-aot-spec-") as td:
            path = Path(td) / "spec.aura"
            path.write_text(source)
            base = _run(path, None, "direct")
            self.assertEqual(base["stdout"].strip(), "4950\n3.75\n#t\n42", base["stderr"][-400:])
            ir = _run(path, None, "ir")
            self.assertEqual(ir["stdout"], base["stdout"], ir["stderr"][-400:])
            self.assertEqual(ir["rc"], base["rc"])

            spec = _emit_c_run(path, _env(None), keep_source=True)
            self.assertEqual(spec["status"], "ran", spec["stderr"][-800:])
            self.assertEqual(spec["stdout"], base["stdout"])
            self.assertEqual(spec["rc"], base["rc"])
            self.assertIn("static-specialized", spec["source"])
            self.assertIn("int64_t n_", spec["source"])
            self.assertIn("double n_", spec["source"])
            self.assertIn("int n_", spec["source"])
            # A Dynamic parameter is not a specialization candidate; the
            # emitter must not guess a native kind for it.
            self.assertNotRegex(spec["source"], r"function \d+ dyn \(static-specialized\)")

            generic_env = _env(None)
            generic_env["AURA_AOT_C_SPECIALIZE"] = "0"
            generic = _emit_c_run(path, generic_env, keep_source=True)
            self.assertEqual(generic["status"], "ran", generic["stderr"][-800:])
            self.assertEqual(generic["stdout"], base["stdout"])
            self.assertEqual(generic["rc"], base["rc"])
            self.assertNotIn("static-specialized", generic["source"])

    def test_three_way_aot_c(self) -> None:
        lines, failures = three_way_report()
        print("\n".join(lines))
        self.assertGreater(len(lines), 2)
        self.assertEqual(failures, [], "\n".join(failures))

    def test_three_way_injected_add_is_red(self) -> None:
        # Mistranslate + as subtraction in the generated C. The gate must
        # report a diff; this program is not on the allowlist.
        with tempfile.TemporaryDirectory(prefix="aura-inject-") as td:
            src = Path(td) / "injected_add.aura"
            # Parameters keep the add in the C. A literal (+ 1 2) is folded
            # to 3 before emit, so rewriting aura_c_add would not fire.
            src.write_text("(define (add a b) (+ a b))\n(display (add 1 2))\n(newline)\n")
            out_c = Path(td) / "out.c"
            out_b = Path(td) / "out"
            emitted = subprocess.run(
                [str(AURA_BIN), "--emit-c", str(src), str(out_c)],
                capture_output=True,
                text=True,
                env=_env(None),
                timeout=wait_utils.scaled_timeout(120),
                stdin=subprocess.DEVNULL,
            )
            self.assertEqual(emitted.returncode, 0, emitted.stderr[-400:])
            text = out_c.read_text()
            self.assertIn("= aura_c_add(", text)
            out_c.write_text(text.replace("= aura_c_add(", "= aura_c_sub("))
            compiled = subprocess.run(
                _cc_argv(str(out_c), str(out_b)),
                capture_output=True,
                text=True,
                timeout=wait_utils.scaled_timeout(120),
            )
            self.assertEqual(compiled.returncode, 0, compiled.stderr[-400:])
            ran = subprocess.run([str(out_b)], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(30))
            base = {"stdout": "3\n", "rc": "0", "loc": "-", "stderr": "", "status": "ran"}
            got = {
                "stdout": ran.stdout or "",
                "rc": str(ran.returncode),
                "loc": "-",
                "stderr": ran.stderr or "",
                "status": "ran",
            }
            status, detail = _judge("injected_add.aura", "aot-c", base, got, _allowlist())
            self.assertEqual(status, "diff", detail)
            self.assertIn("-", detail)
            self.assertTrue("3" in detail and "-1" in detail, detail)
            saved_dir = os.environ.get("AURA_THREE_WAY_DIR")
            os.environ["AURA_THREE_WAY_DIR"] = td
            try:
                _archive_three_way("injected_add.aura", {"source": out_c.read_text()}, detail)
            finally:
                if saved_dir is None:
                    os.environ.pop("AURA_THREE_WAY_DIR", None)
                else:
                    os.environ["AURA_THREE_WAY_DIR"] = saved_dir
            self.assertTrue((Path(td) / "injected_add.aura.c").is_file())
            self.assertIn("-1", (Path(td) / "injected_add.aura.diff").read_text())

    def test_located_refusal_is_not_a_diff(self) -> None:
        base = {"stdout": "3\n", "rc": "0", "loc": "-", "stderr": "", "status": "ran"}
        refused = {
            "stdout": "",
            "rc": "-",
            "loc": "1:11",
            "stderr": "error: sample.aura:1:11: cannot emit C: sqrt (unsupported)",
            "status": "rejected",
        }
        status, detail = _judge("sample.aura", "aot-c", base, refused, [])
        self.assertEqual(status, "rejected")
        self.assertEqual(detail, "1:11")
        bare = dict(refused)
        bare["loc"] = "-"
        bare["status"] = "unlocated"
        status, detail = _judge("sample.aura", "aot-c", base, bare, [])
        self.assertEqual(status, "diff")

    def test_emit_c_unsupported_is_located(self) -> None:
        """A form --emit-c cannot implement is a located refusal, or it matches."""
        saved = {
            key: os.environ.get(key) for key in ("AURA_STDLIB_DIR", "AURA_RUNTIME_DIR", "AURA_PATH", "XDG_RUNTIME_DIR")
        }
        os.environ["AURA_STDLIB_DIR"] = str(ROOT / "lib" / "std")
        os.environ["AURA_RUNTIME_DIR"] = str(ROOT / "lib")
        os.environ["AURA_PATH"] = str(ROOT / "lib")
        os.environ["XDG_RUNTIME_DIR"] = "/tmp"
        try:
            self._emit_c_unsupported_body()
        finally:
            for key, value in saved.items():
                if value is None:
                    os.environ.pop(key, None)
                else:
                    os.environ[key] = value

    def _emit_c_unsupported_body(self) -> None:
        env = _env(None)

        def emit(name: str, source: str, extra: dict[str, str] | None = None):
            with tempfile.TemporaryDirectory(prefix="aura-emit-c-") as td:
                path = Path(td) / f"{name}.aura"
                out_c = Path(td) / "out.c"
                path.write_text(source)
                run_env = dict(env)
                if extra:
                    run_env.update(extra)
                proc = subprocess.run(
                    [str(AURA_BIN), "--emit-c", str(path), str(out_c)],
                    capture_output=True,
                    text=True,
                    env=run_env,
                    timeout=wait_utils.scaled_timeout(120),
                    stdin=subprocess.DEVNULL,
                    cwd=td,
                )
                return proc, out_c.is_file(), path

        def assert_refused(name: str, source: str, needles: tuple[str, ...], rc: int = 1) -> None:
            proc, wrote, _path = emit(name, source)
            err = proc.stderr or ""
            self.assertEqual(proc.returncode, rc, f"{name}: rc={proc.returncode} {err[-400:]!r}")
            self.assertFalse(wrote, f"{name}: refused emit still wrote C")
            for needle in needles:
                self.assertIn(needle, err, f"{name}: {err[-500:]!r}")

        assert_refused(
            "both",
            "(display (sqrt 1)) (display (eval 1))\n",
            (
                ":1:30:",
                "cannot emit C: eval (reject-nontarget: eval)",
            ),
        )
        assert_refused(
            "define-nosuch",
            "(define (f) (nosuch 1))\n",
            (":1:14:", "unbound variable: nosuch"),
            rc=4,
        )
        assert_refused("bare-nosuch", "(nosuch)\n", (":1:2:", "unbound variable: nosuch"), rc=4)
        assert_refused(
            "exists",
            '(display (file-exists? "/etc/passwd"))\n',
            (":1:11:", "unbound variable: file-exists?"),
            rc=4,
        )
        nowrite = "/tmp/aura-5551-gate-nowrite.txt"
        if os.path.exists(nowrite):
            os.remove(nowrite)
        assert_refused(
            "write",
            f'(display (write-file "{nowrite}" "x"))\n',
            (":1:11:", "cannot emit C: write-file (no native implementation)"),
        )
        self.assertFalse(os.path.exists(nowrite), "refused write-file created its target")

        for source, name, category in (
            ("(display (llm:complete 1))\n", "llm:complete", "llm"),
            ("(display (fiber:spawn 1))\n", "fiber:spawn", "fiber"),
            ("(display (mutate:undo 1))\n", "mutate:undo", "mutate"),
            ("(display (channel:create 1))\n", "channel:create", "channel"),
            ("(display (offload:run 1))\n", "offload:run", "offload"),
            ("(display (parallel-intend 1))\n", "parallel-intend", "orch"),
            ("(display (agent:step 1))\n", "agent:step", "agent"),
            ("(display (send 1))\n", "send", "bus"),
            ("(display (evolve-strategy 1))\n", "evolve-strategy", "evo"),
            ("(display (workspace 1))\n", "workspace", "workspace"),
            ("(display (query 1))\n", "query", "query"),
        ):
            assert_refused(
                category,
                source,
                (":1:11:", f"cannot emit C: {name} (reject-nontarget: {category})"),
            )

        missing, wrote, _path = emit(
            "missing",
            "(display 1)\n",
            {"AURA_AOT_C_COVERAGE": "/tmp/no-such-aot-coverage.json"},
        )
        self.assertEqual(missing.returncode, 1, missing.stderr[-300:])
        self.assertFalse(wrote)
        self.assertIn("cannot emit C: coverage table not found", missing.stderr or "")

        for name, source, want in (
            ("hash", '(define h (make-hash)) (hash-set! h "a" 1) (display (hash-ref h "a"))\n', "1"),
            ("sqrt-comment", "; note\n(display (sqrt 1))\n", "1.0"),
            ("make-vector", "(define v (make-vector 3 0)) (vector-set! v 1 5) (display (vector-ref v 1))\n", "5"),
            ("sort", "(display (sort (list 3 1 2) <))\n", "(1 2 3)"),
            ("assoc", '(display (assoc 2 (list (list 1 "a") (list 2 "b"))))\n', "(2 b)"),
            (
                "char-nested",
                '(require "std/char" all:)\n(define (check) (eq? (char-upper-case? 65) #t))\n(display (check))\n',
                "#t",
            ),
            (
                "hash-nested",
                '(require "std/hash" all:)\n'
                "(define (check)\n"
                "  (let ((h (hash 1 'a)))\n"
                "    (let ((h2 (hash-set h 3 'c)))\n"
                "      (and (= (hash-length h) 1) (= (hash-length h2) 2)))))\n"
                "(display (check))\n",
                "#t",
            ),
            (
                "list-tail-nested",
                '(require "std/list" all:)\n(define (check xs) (list-tail xs 1))\n(display (check (list 1 2 3)))\n',
                "(2 3)",
            ),
            ("mul", "(display (+ 1 (* 2 3)))\n", "7"),
            (
                "quote-nil",
                "(display (quote (((() . 1) . 2) . 3)))\n",
                "(((() . 1) . 2) . 3)",
            ),
            ("try-const", "(display (try 1 (catch e 2)))\n", "1"),
            ("try-error", '(display (try (error "boom") (catch e "caught")))\n', "caught"),
            ("try-nested", '(display (try (try (error "inner") (catch e (error "outer"))) (catch e e)))\n', "outer"),
            ("try-rethrow", '(display (try (try (error "boom") (catch e (raise e))) (catch e e)))\n', "boom"),
            ("try-cross", '(define (boom) (error "x"))\n(display (try (boom) (catch e e)))\n', "x"),
        ):
            with tempfile.TemporaryDirectory(prefix="aura-emit-c-") as td:
                path = Path(td) / f"{name}.aura"
                path.write_text(source)
                got = _run_aot_c(path)
                base = _run(path, None, "direct")
                self.assertEqual(got["status"], "ran", f"{name}: {got['stderr'][-400:]}")
                self.assertEqual(got["stdout"].strip(), want, got)
                self.assertEqual(base["stdout"].strip(), want, base["stderr"][-300:])
                self.assertEqual(got["rc"], base["rc"])

        with tempfile.TemporaryDirectory(prefix="aura-emit-c-") as td:
            path = Path(td) / "overflow.aura"
            out_c = Path(td) / "out.c"
            path.write_text("(display (* 4611686018427387903 2))\n")
            proc = subprocess.run(
                [str(AURA_BIN), "--emit-c", str(path), str(out_c)],
                capture_output=True,
                text=True,
                env=env,
                timeout=wait_utils.scaled_timeout(120),
                stdin=subprocess.DEVNULL,
                cwd=td,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr[-400:])
            self.assertTrue(out_c.is_file(), "overflow of * is a runtime difference, not a compile refusal")

    def test_fixnum_overflow_four_faces(self) -> None:
        """#5558: + - * negation, abs, quotient agree, and both C checks agree."""
        bounds = ROOT / "tests" / "cross_mode" / "three_way" / "overflow_bounds.aura"
        direct = _run(bounds, None, "direct")
        ir = _run(bounds, None, "ir")
        jit = subprocess.run(
            [str(AURA_BIN), "--quiet", "--jit", str(bounds)],
            capture_output=True,
            text=True,
            env=_env(None),
            timeout=wait_utils.scaled_timeout(180),
            stdin=subprocess.DEVNULL,
        )
        aot = _run_aot_c(bounds)
        self.assertEqual(direct["rc"], "0", direct["stderr"][-400:])
        self.assertIn("integer overflow", direct["stdout"])
        self.assertEqual(ir["stdout"], direct["stdout"], ir["stderr"][-400:])
        self.assertEqual(ir["rc"], direct["rc"])
        self.assertEqual(jit.returncode, 0, jit.stderr[-400:])
        self.assertEqual(jit.stdout, direct["stdout"], jit.stderr[-400:])
        self.assertEqual(aot["status"], "ran", aot["stderr"][-400:])
        self.assertEqual(aot["stdout"], direct["stdout"], aot["stderr"][-400:])
        self.assertEqual(aot["rc"], direct["rc"])

        shown = ROOT / "tests" / "cross_mode" / "three_way" / "overflow_mul.aura"
        want = "error: type error: integer overflow\n"
        for mode in ("direct", "ir"):
            got = _run(shown, None, mode)
            self.assertEqual(got["stderr"], want, mode)
            self.assertEqual(got["rc"], "1", mode)
            # The form after display is (newline). The overflow is reported
            # and that newline still runs, so stdout is one blank line.
            self.assertEqual(got["stdout"], "\n", mode)
            self.assertEqual(got["loc"], "-", mode)
        jit_mul = subprocess.run(
            [str(AURA_BIN), "--quiet", "--jit", str(shown)],
            capture_output=True,
            text=True,
            env=_env(None),
            timeout=wait_utils.scaled_timeout(180),
            stdin=subprocess.DEVNULL,
        )
        self.assertEqual(jit_mul.returncode, 1, jit_mul.stderr[-400:])
        self.assertEqual(jit_mul.stderr, want, jit_mul.stdout)
        self.assertEqual(jit_mul.stdout, "\n")
        aot_mul = _run_aot_c(shown)
        self.assertEqual(aot_mul["status"], "ran", aot_mul["stderr"][-400:])
        self.assertEqual(aot_mul["stderr"], want)
        self.assertEqual(aot_mul["rc"], "1")
        self.assertEqual(aot_mul["stdout"], "\n")
        self.assertEqual(aot_mul["loc"], "-")

        with tempfile.TemporaryDirectory(prefix="aura-ovf-fb-") as td:
            src = Path(td) / "out.c"
            emitted = subprocess.run(
                [str(AURA_BIN), "--emit-c", str(bounds), str(src)],
                capture_output=True,
                text=True,
                env=_env(None),
                timeout=wait_utils.scaled_timeout(120),
                stdin=subprocess.DEVNULL,
            )
            self.assertEqual(emitted.returncode, 0, emitted.stderr[-400:])
            runs = []
            for flag in (None, "-DAURA_C_OVERFLOW_BUILTIN=0"):
                binary = Path(td) / ("builtin" if flag is None else "fallback")
                argv = _cc_argv(str(src), str(binary))
                if flag is not None:
                    argv.insert(1, flag)
                compiled = subprocess.run(argv, capture_output=True, text=True, timeout=wait_utils.scaled_timeout(120))
                self.assertEqual(compiled.returncode, 0, (flag or "builtin") + (compiled.stderr or "")[-500:])
                ran = subprocess.run(
                    [str(binary)], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60)
                )
                runs.append(ran)
            self.assertEqual(runs[1].returncode, runs[0].returncode)
            self.assertEqual(runs[1].stdout, runs[0].stdout)
            self.assertEqual(runs[1].stderr, runs[0].stderr)
            self.assertEqual(runs[0].stdout, direct["stdout"])

    def test_emit_without_cc_and_doctor(self) -> None:
        """No compiler: emit-c still writes C; emit-binary names the dependency."""
        env = _env(None)
        env["AURA_STDLIB_DIR"] = str(ROOT / "lib" / "std")
        env["AURA_RUNTIME_DIR"] = str(ROOT / "lib")
        env["AURA_PATH"] = str(ROOT / "lib")
        env["XDG_RUNTIME_DIR"] = "/tmp"
        with tempfile.TemporaryDirectory(prefix="aura-cc-") as td:
            doctor = subprocess.run(
                [str(AURA_BIN), "doctor"],
                capture_output=True,
                text=True,
                env=env,
                timeout=wait_utils.scaled_timeout(60),
                stdin=subprocess.DEVNULL,
                cwd=td,
            )
            self.assertEqual(doctor.returncode, 0, doctor.stderr[-400:])
            self.assertIn("\nversion: ", "\n" + doctor.stdout)
            self.assertNotIn("version: -", doctor.stdout)
            self.assertNotIn("target: -", doctor.stdout)
            self.assertIn("c17: yes", doctor.stdout)
            self.assertIn("builtin-overflow: yes", doctor.stdout)
            self.assertIn("pic: -fPIC", doctor.stdout)
            src = Path(td) / "add.aura"
            out_c = Path(td) / "add.c"
            src.write_text("(display (+ 1 2))\n(newline)\n")
            emitted = subprocess.run(
                [str(AURA_BIN), "--emit-c", str(src), str(out_c)],
                capture_output=True,
                text=True,
                env=env,
                timeout=wait_utils.scaled_timeout(120),
                stdin=subprocess.DEVNULL,
                cwd=ROOT,
            )
            self.assertEqual(emitted.returncode, 0, emitted.stderr[-400:])
            text = out_c.read_text()
            self.assertIn("#define AURA_CC_C17 1", text)
            self.assertIn("#define AURA_C_OVERFLOW_BUILTIN 1", text)
            self.assertIn("/* cc probe:", text)
            for compiler in ("gcc", "clang"):
                binary = shutil.which(compiler)
                self.assertIsNotNone(binary, compiler)
                out_b = Path(td) / compiler
                argv = _cc_argv(str(out_c), str(out_b))
                argv[0] = binary
                compiled = subprocess.run(argv, capture_output=True, text=True, timeout=wait_utils.scaled_timeout(120))
                self.assertEqual(compiled.returncode, 0, compiler + (compiled.stderr or "")[-500:])
                ran = subprocess.run(
                    [str(out_b)], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(30)
                )
                self.assertEqual(ran.returncode, 0, ran.stderr[-300:])
                self.assertEqual(ran.stdout, "3\n")
            native = Path(td) / "native"
            binary_emit = subprocess.run(
                [str(AURA_BIN), "--emit-binary", str(src), str(native)],
                capture_output=True,
                text=True,
                env=env,
                timeout=wait_utils.scaled_timeout(180),
                stdin=subprocess.DEVNULL,
                cwd=ROOT,
            )
            self.assertEqual(binary_emit.returncode, 0, binary_emit.stderr[-800:])
            self.assertTrue(native.is_file())
            info = subprocess.run(
                ["readelf", "-h", str(native)], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(30)
            )
            self.assertEqual(info.returncode, 0, info.stderr[-200:])
            self.assertIn("DYN", info.stdout)
            ran_native = subprocess.run(
                [str(native)], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(30)
            )
            self.assertEqual(ran_native.returncode, 0, ran_native.stderr[-300:])
            self.assertEqual(ran_native.stdout, "3\n")

            hidden = tempfile.mkdtemp(prefix="aura-no-cc-")
            try:
                blind = dict(env)
                blind["PATH"] = hidden
                blind.pop("CC", None)
                blind.pop("AURA_CC", None)
                plain = subprocess.run(
                    [str(AURA_BIN), "-e", "(display (+ 1 2))"],
                    capture_output=True,
                    text=True,
                    env=blind,
                    timeout=wait_utils.scaled_timeout(60),
                    stdin=subprocess.DEVNULL,
                    cwd=td,
                )
                self.assertEqual(plain.returncode, 0, plain.stderr[-400:])
                self.assertIn("3", plain.stdout)
                out_blind = Path(td) / "blind.c"
                emit_blind = subprocess.run(
                    [str(AURA_BIN), "--emit-c", str(src), str(out_blind)],
                    capture_output=True,
                    text=True,
                    env=blind,
                    timeout=wait_utils.scaled_timeout(120),
                    stdin=subprocess.DEVNULL,
                    cwd=ROOT,
                )
                self.assertEqual(emit_blind.returncode, 0, emit_blind.stderr[-400:])
                blind_text = out_blind.read_text()
                self.assertIn("/* cc probe: not found; GNU extensions off */", blind_text)
                self.assertIn("#define AURA_CC_C17 0", blind_text)
                self.assertIn("#define AURA_C_OVERFLOW_BUILTIN 0", blind_text)
                missing = Path(td) / "should-not-exist"
                emit_bin = subprocess.run(
                    [str(AURA_BIN), "--emit-binary", str(src), str(missing)],
                    capture_output=True,
                    text=True,
                    env=blind,
                    timeout=wait_utils.scaled_timeout(60),
                    stdin=subprocess.DEVNULL,
                    cwd=td,
                )
                self.assertNotEqual(emit_bin.returncode, 0)
                self.assertIn("cc is required", emit_bin.stderr)
                self.assertIn("docs/install.md", emit_bin.stderr)
                self.assertFalse(missing.exists())
                self.assertNotIn("PIE/PIC", emit_bin.stderr)
                doctor_blind = subprocess.run(
                    [str(AURA_BIN), "--doctor"],
                    capture_output=True,
                    text=True,
                    env=blind,
                    timeout=wait_utils.scaled_timeout(30),
                    stdin=subprocess.DEVNULL,
                    cwd=td,
                )
                self.assertEqual(doctor_blind.returncode, 1)
                self.assertIn("cc: not found", doctor_blind.stdout)
                self.assertIn("version: -", doctor_blind.stdout)
                self.assertIn("c17: no", doctor_blind.stdout)
                self.assertIn("cc is required", doctor_blind.stderr)
            finally:
                os.rmdir(hidden)

    def test_aot_effect_grant_prod(self) -> None:
        """#5560: prod denies write, exec, and network on the interpreter and both emit faces.

        read-file and getenv stay allowed on the interpreter. Emit refuses
        those names as unimplemented and does not say effect-denied.
        """
        env = dict(os.environ)
        for key in ("AURA_SANDBOX", "AURA_PRESET", "AURA_EFFECT_PROBE_UNSET"):
            env.pop(key, None)
        env["AURA_STDLIB_DIR"] = str(ROOT / "lib" / "std")
        env["AURA_RUNTIME_DIR"] = str(ROOT / "lib")
        env["AURA_PATH"] = str(ROOT / "lib")
        env["XDG_RUNTIME_DIR"] = "/tmp"

        def run(argv: list[str], timeout: int = 90) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                argv,
                capture_output=True,
                text=True,
                env=env,
                timeout=timeout,
                stdin=subprocess.DEVNULL,
                cwd=ROOT,
            )

        def assert_denied(proc: subprocess.CompletedProcess[str], label: str, denial: str, loc: str) -> None:
            err = proc.stderr or ""
            self.assertEqual(proc.returncode, 4, f"{label}: rc={proc.returncode} {err[-700:]!r}")
            self.assertIn(denial, err, f"{label}: {err[-700:]!r}")
            self.assertIn(loc, err, f"{label}: {err[-700:]!r}")
            self.assertIn("hint: run 'aura --grant ", err, f"{label}: {err[-700:]!r}")
            self.assertNotIn("emitted", proc.stdout or "")

        def assert_unimplemented(proc: subprocess.CompletedProcess[str], label: str, needle: str, loc: str) -> None:
            err = proc.stderr or ""
            self.assertEqual(proc.returncode, 1, f"{label}: rc={proc.returncode} {err[-700:]!r}")
            self.assertIn(needle, err, f"{label}: {err[-700:]!r}")
            self.assertIn(loc, err, f"{label}: {err[-700:]!r}")
            self.assertNotIn("effect-denied", err, f"{label}: {err[-700:]!r}")

        with tempfile.TemporaryDirectory(prefix="aura-effect-") as td:
            root = Path(td)
            readable = root / "readable.txt"
            readable.write_text("hello\n")
            side = root / "side.txt"
            touched = root / "pwned"

            def source(name: str, text: str) -> Path:
                path = root / name
                path.write_text(text)
                return path

            read_src = source("read.aura", f'(display (read-file "{readable}"))\n')
            env_src = source(
                "env.aura",
                '(display (getenv "AURA_EFFECT_PROBE_UNSET"))\n(newline)\n',
            )
            write_src = source("write.aura", f'(write-file "{side}" "x")\n')
            proc_src = source(
                "proc.aura",
                f'(require "std/process")\n(shell "touch {touched}")\n',
            )
            net_src = source(
                "net.aura",
                '(require "std/net")\n(http-get "http://127.0.0.1:1")\n',
            )

            def faces(src: Path) -> tuple:
                out_c = root / f"{src.stem}.c"
                out_b = root / f"{src.stem}.bin"
                interp = run([str(AURA_BIN), "--preset", "prod", "--quiet", str(src)])
                emit_c = run([str(AURA_BIN), "--preset", "prod", "--emit-c", str(src), str(out_c)])
                emit_b = run([str(AURA_BIN), "--preset", "prod", "--emit-binary", str(src), str(out_b)])
                return interp, emit_c, emit_b, out_c, out_b

            interp, emit_c, emit_b, out_c, out_b = faces(read_src)
            self.assertEqual(interp.returncode, 0, interp.stderr[-400:])
            self.assertEqual(interp.stdout, "hello\n")
            self.assertNotIn("effect-denied", interp.stderr or "")
            assert_unimplemented(emit_c, "read emit-c", "cannot emit C: read-file (no native implementation)", ":1:11:")
            assert_unimplemented(
                emit_b,
                "read emit-binary",
                "cannot emit C: read-file (no native implementation)",
                ":1:11:",
            )
            self.assertFalse(out_c.exists())
            self.assertFalse(out_b.exists())

            interp, emit_c, emit_b, out_c, out_b = faces(env_src)
            self.assertEqual(interp.returncode, 0, interp.stderr[-400:])
            self.assertEqual(interp.stdout, "#f\n")
            self.assertNotIn("effect-denied", interp.stderr or "")
            assert_unimplemented(emit_c, "env emit-c", "cannot emit C: getenv (no native implementation)", ":1:11:")
            assert_unimplemented(
                emit_b,
                "env emit-binary",
                "cannot emit C: getenv (no native implementation)",
                ":1:11:",
            )
            self.assertFalse(out_c.exists())
            self.assertFalse(out_b.exists())

            denial = "effect-denied: write not granted tenant=0 op=write-file"
            interp, emit_c, emit_b, out_c, out_b = faces(write_src)
            assert_denied(interp, "write interp", denial, ":1:2:")
            assert_denied(emit_c, "write emit-c", denial, ":1:2:")
            assert_denied(emit_b, "write emit-binary", denial, ":1:2:")
            self.assertFalse(side.exists(), "write-file created its target")
            self.assertFalse(out_c.exists())
            self.assertFalse(out_b.exists())

            ordered = root / "order.c"
            order_proc = run([str(AURA_BIN), "--emit-c", "--preset", "prod", str(write_src), str(ordered)])
            assert_denied(order_proc, "preset after mode", denial, ":1:2:")
            self.assertFalse(ordered.exists())
            self.assertFalse(side.exists())

            for mode, needle, artifact in (
                ("--emit-c", "cannot emit C: write-file (no native implementation)", root / "dev.c"),
                (
                    "--emit-binary",
                    "cannot emit C: write-file (no native implementation)",
                    root / "dev.bin",
                ),
            ):
                dev = run([str(AURA_BIN), "--preset", "dev", mode, str(write_src), str(artifact)])
                assert_unimplemented(dev, f"dev {mode}", needle, ":1:2:")
                self.assertFalse(side.exists(), f"dev {mode} created the target")
                self.assertFalse(artifact.exists())

            no_grant = "takes no --grant"
            for argv in (
                [str(AURA_BIN), "--preset", "prod", "--grant", "write", "--quiet", str(write_src)],
                [
                    str(AURA_BIN),
                    "--preset",
                    "prod",
                    "--grant",
                    "write",
                    "--emit-c",
                    str(write_src),
                    str(root / "grant.c"),
                ],
                [
                    str(AURA_BIN),
                    "--preset",
                    "prod",
                    "--grant",
                    "write",
                    "--emit-binary",
                    str(write_src),
                    str(root / "grant.bin"),
                ],
            ):
                proc = run(argv)
                err = proc.stderr or ""
                self.assertNotEqual(proc.returncode, 0, err[-400:])
                self.assertIn(no_grant, err, err[-400:])
            self.assertFalse(side.exists())
            self.assertFalse((root / "grant.c").exists())
            self.assertFalse((root / "grant.bin").exists())

            exec_denial = "effect-denied: exec not granted tenant=0 op=shell"
            interp, emit_c, emit_b, out_c, out_b = faces(proc_src)
            assert_denied(interp, "shell interp", exec_denial, ":2:2:")
            assert_denied(emit_c, "shell emit-c", exec_denial, ":2:2:")
            assert_denied(emit_b, "shell emit-binary", exec_denial, ":2:2:")
            self.assertFalse(touched.exists(), "shell ran")
            self.assertFalse(out_c.exists())
            self.assertFalse(out_b.exists())

            net_denial = "effect-denied: network not granted tenant=0 op=http-get"
            interp, emit_c, emit_b, out_c, out_b = faces(net_src)
            assert_denied(interp, "http interp", net_denial, ":2:2:")
            assert_denied(emit_c, "http emit-c", net_denial, ":2:2:")
            assert_denied(emit_b, "http emit-binary", net_denial, ":2:2:")
            self.assertFalse(out_c.exists())
            self.assertFalse(out_b.exists())

    def test_aot_host_so_reload(self) -> None:
        """Host .so: evolution KEEP, aot:reload, rebind falls back; contract blocks freeze.

        A third program reloads `(box x)` and overlaps fiber calls with `(gc-heap)`.
        """
        env = dict(os.environ)
        for key in ("AURA_SANDBOX", "AURA_PRESET", "AURA_EFFECT_PROBE_UNSET"):
            env.pop(key, None)
        env["AURA_PRESET"] = "ci"
        env["AURA_STDLIB_DIR"] = str(ROOT / "lib" / "std")
        env["AURA_RUNTIME_DIR"] = str(ROOT / "lib")
        env["AURA_PATH"] = str(ROOT / "lib")
        env["XDG_RUNTIME_DIR"] = "/tmp"

        def run(src: Path) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                [str(AURA_BIN), "--quiet", "--grant", "ffi", str(src)],
                capture_output=True,
                text=True,
                env=env,
                timeout=wait_utils.scaled_timeout(180),
                stdin=subprocess.DEVNULL,
                cwd=ROOT,
            )

        def fields(text: str) -> dict[str, str]:
            out: dict[str, str] = {}
            for line in text.splitlines():
                key, _, val = line.partition(" ")
                if key:
                    out[key] = val
            return out

        with tempfile.TemporaryDirectory(prefix="aura-host-so-") as td:
            root = Path(td)
            keep_so = root / "inc.so"
            block_so = root / "blocked.so"
            box_so = root / "box.so"

            keep = root / "keep.aura"
            keep.write_text(
                '(require "std/evo-core" all:)\n'
                '(set-code "(define (inc x) x)")\n'
                "(eval-current)\n"
                '(display "v0 ")\n'
                "(display (inc 41))\n"
                "(newline)\n"
                "(define (prop s gen slot rng)\n"
                '  (hash "genome" "(lambda (x) (+ x 1))" "target" "inc"))\n'
                '(define s (evo:search (hash "algo" "mock" "seed" 1 "budget" 2 "pop" 1 "proposer" prop)))\n'
                "(define batch (evo:ask s 1))\n"
                '(evo:tell! s batch (list (hash "objectives" (hash "v" 1) "constraints" (hash "ok" 0.0))))\n'
                "(define committed (evo:commit! s (car batch)))\n"
                '(display "commit ")\n'
                '(display (if committed "yes" "no"))\n'
                "(newline)\n"
                '(display "v1 ")\n'
                "(display (inc 41))\n"
                "(newline)\n"
                f'(define frozen (aot:freeze-host "inc" "{keep_so}"))\n'
                '(display "frozen ")\n'
                '(display (if frozen "yes" "no"))\n'
                "(newline)\n"
                f'(define reloaded (aot:reload "{keep_so}"))\n'
                '(display "reloaded ")\n'
                '(display (if reloaded "yes" "no"))\n'
                "(newline)\n"
                '(display "v2 ")\n'
                "(display (inc 41))\n"
                "(newline)\n"
                '(display "disp1 ")\n'
                '(display (stats:get "aot:host-dispatch-count"))\n'
                "(newline)\n"
                '(define rebound (eq? (mutate :rebind "inc" "(lambda (x) (+ x 2))" "host") #t))\n'
                '(display "rebind ")\n'
                '(display (if rebound "yes" "no"))\n'
                "(newline)\n"
                '(display "v3 ")\n'
                "(display (inc 41))\n"
                "(newline)\n"
                '(display "disp2 ")\n'
                '(display (stats:get "aot:host-dispatch-count"))\n'
                "(newline)\n"
            )
            kept = run(keep)
            self.assertEqual(kept.returncode, 0, (kept.stdout + kept.stderr)[-1500:])
            got = fields(kept.stdout)
            self.assertEqual(got.get("v0"), "41", kept.stdout)
            self.assertEqual(got.get("commit"), "yes", kept.stdout + kept.stderr[-800:])
            self.assertEqual(got.get("v1"), "42", kept.stdout)
            self.assertEqual(got.get("frozen"), "yes", kept.stdout + kept.stderr[-800:])
            self.assertEqual(got.get("reloaded"), "yes", kept.stdout + kept.stderr[-800:])
            self.assertEqual(got.get("v2"), "42", kept.stdout)
            self.assertEqual(got.get("rebind"), "yes", kept.stdout + kept.stderr[-800:])
            self.assertEqual(got.get("v3"), "43", kept.stdout)
            disp1 = int(got["disp1"])
            disp2 = int(got["disp2"])
            self.assertGreaterEqual(disp1, 1, kept.stdout)
            self.assertEqual(disp2, disp1, kept.stdout)
            self.assertTrue(keep_so.is_file(), "host .so was not written")

            blocked = root / "block.aura"
            blocked.write_text(
                '(require "std/contract" all:)\n'
                '(set-code "(define (inc x) (+ x 1))")\n'
                "(eval-current)\n"
                '(define s (contract:protect (contract:set) "inc"))\n'
                "(contract:activate! s)\n"
                f'(define frozen (aot:freeze-host "inc" "{block_so}"))\n'
                '(display "frozen ")\n'
                '(display (if frozen "yes" "no"))\n'
                "(newline)\n"
                "(define fail (contract:last-failure))\n"
                '(display "failure ")\n'
                '(display (if (hash? fail) "yes" "no"))\n'
                "(newline)\n"
                '(display "ok ")\n'
                '(display (if (contract:report-ok? fail) "yes" "no"))\n'
                "(newline)\n"
            )
            refused = run(blocked)
            self.assertEqual(refused.returncode, 0, (refused.stdout + refused.stderr)[-1500:])
            bad = fields(refused.stdout)
            self.assertEqual(bad.get("frozen"), "no", refused.stdout + refused.stderr[-800:])
            self.assertEqual(bad.get("failure"), "yes", refused.stdout)
            self.assertEqual(bad.get("ok"), "no", refused.stdout)
            self.assertFalse(block_so.exists(), "a refused freeze still wrote a .so")

            heap = root / "heap.aura"
            heap.write_text(
                '(set-code "(define (box x) (cons x x))")\n'
                "(eval-current)\n"
                f'(define frozen (aot:freeze-host "box" "{box_so}"))\n'
                '(display "frozen ")\n'
                '(display (if frozen "yes" "no"))\n'
                "(newline)\n"
                f'(define reloaded (aot:reload "{box_so}"))\n'
                '(display "reloaded ")\n'
                '(display (if reloaded "yes" "no"))\n'
                "(newline)\n"
                "(define (worker)\n"
                "  (let loop ((i 0) (bad 0))\n"
                "    (if (>= i 80)\n"
                "        bad\n"
                "        (let ((p (box i)))\n"
                "          (loop (+ i 1)\n"
                "                (+ bad (if (and (pair? p) (= (car p) i) (= (cdr p) i)) 0 1)))))))\n"
                "(define f1 (fiber:spawn (lambda () (worker))))\n"
                "(define f2 (fiber:spawn (lambda () (worker))))\n"
                "(define f3 (fiber:spawn (lambda () (worker))))\n"
                "(define f4 (fiber:spawn (lambda () (worker))))\n"
                "(define swept\n"
                "  (let loop ((i 0) (n 0))\n"
                "    (if (>= i 40)\n"
                "        n\n"
                "        (loop (+ i 1) (+ n (if (gc-heap) 1 0))))))\n"
                "(define badn (+ (fiber:join f1) (fiber:join f2) (fiber:join f3) (fiber:join f4)))\n"
                '(display "bad ")\n'
                "(display badn)\n"
                "(newline)\n"
                '(display "scans ")\n'
                '(display (stats:get "aot:host-gc-scans"))\n'
                "(newline)\n"
                '(display "disp ")\n'
                '(display (stats:get "aot:host-dispatch-count"))\n'
                "(newline)\n"
                '(display "swept ")\n'
                "(display swept)\n"
                "(newline)\n"
            )
            raced = run(heap)
            self.assertEqual(raced.returncode, 0, (raced.stdout + raced.stderr)[-1500:])
            race = fields(raced.stdout)
            self.assertEqual(race.get("frozen"), "yes", raced.stdout + raced.stderr[-800:])
            self.assertEqual(race.get("reloaded"), "yes", raced.stdout + raced.stderr[-800:])
            self.assertEqual(race.get("bad"), "0", raced.stdout)
            self.assertGreaterEqual(int(race["scans"]), 40, raced.stdout)
            self.assertGreaterEqual(int(race["disp"]), 320, raced.stdout)
            self.assertTrue(box_so.is_file())

    @unittest.skipUnless(os.environ.get("AURA_STARTER_KITS"), "set AURA_STARTER_KITS to run the kit leg")
    def test_evolve_strategy_summary_every_face(self) -> None:
        kit = Path(os.environ["AURA_STARTER_KITS"]) / "kits" / "evolve-strategy"
        steps = os.environ.get("KIT_STEPS", "20")
        summaries = {}
        for s, d in FACES:
            with tempfile.TemporaryDirectory() as out:
                env = _env(STRICTS[s]) | {"KIT_STEPS": steps, "KIT_OUT": out}
                argv = (
                    [str(AURA_BIN), "--quiet", "--grant", f"write:{out}/"]
                    + (["--load"] if d == "load" else [])
                    + ["main.aura"]
                )
                p = subprocess.run(
                    argv,
                    cwd=kit,
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=wait_utils.scaled_timeout(900),
                    stdin=subprocess.DEVNULL,
                )
                self.assertEqual(p.returncode, 0, f"{s}/{d}: {p.stderr[-800:]}")
                summaries[f"{s}/{d}"] = json.loads((Path(out) / "summary.json").read_text())
        base = summaries["default/direct"]
        for face, sm in summaries.items():
            self.assertEqual(sm, base, f"{face}: summary.json differs")

    def test_emit_binary_links_c_backend(self) -> None:
        """#5562: --emit-binary is emit-c plus cc plus libaura_rt."""
        banned = (
            "aura_emit_native_file",
            "aot_flat_functions_to_binary",
            "emit_native_object_llvm",
            "generate_registration_c",
        )
        sources = [
            ROOT / "src" / "main.cpp",
            ROOT / "src" / "compiler" / "aura_jit_bridge.cpp",
            ROOT / "src" / "compiler" / "aura_jit.cpp",
            ROOT / "src" / "compiler" / "aura_jit.h",
        ]
        for path in sources:
            text = path.read_text()
            for name in banned:
                self.assertNotIn(name, text, f"{path.name} still has {name}")
        main = (ROOT / "src" / "main.cpp").read_text()
        self.assertNotIn("shell wrapper", main)
        self.assertIn("aura_link_emitted_c", (ROOT / "src" / "compiler" / "aura_jit_bridge.cpp").read_text())
        runtime = (ROOT / "lib" / "runtime.c").read_text()
        self.assertIn("int64_t buf[256]", runtime)
        self.assertIn("Issue #5517", runtime)
        env = _env(None)
        env["AURA_STDLIB_DIR"] = str(ROOT / "lib" / "std")
        env["AURA_RUNTIME_DIR"] = str(ROOT / "lib")
        env["AURA_PATH"] = str(ROOT / "lib")
        env["XDG_RUNTIME_DIR"] = "/tmp"
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "inc.aura"
            src.write_text("(define (inc n) (+ n 1))\n(display (inc 41))\n(newline)\n")
            native = Path(td) / "inc"
            emitted = subprocess.run(
                [str(AURA_BIN), "--emit-binary", str(src), str(native)],
                capture_output=True,
                text=True,
                env=env,
                timeout=wait_utils.scaled_timeout(180),
                stdin=subprocess.DEVNULL,
                cwd=ROOT,
            )
            self.assertEqual(emitted.returncode, 0, emitted.stderr[-800:])
            self.assertIn("emitted binary:", emitted.stdout)
            self.assertFalse(Path(str(native) + ".c").exists())
            info = subprocess.run(
                ["readelf", "-h", str(native)], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(30)
            )
            self.assertEqual(info.returncode, 0, info.stderr[-200:])
            self.assertIn("DYN", info.stdout)
            ran = subprocess.run([str(native)], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(30))
            interp = subprocess.run(
                [str(AURA_BIN), str(src)],
                capture_output=True,
                text=True,
                env=env,
                timeout=wait_utils.scaled_timeout(60),
                stdin=subprocess.DEVNULL,
            )
            self.assertEqual(interp.returncode, 0, interp.stderr[-400:])
            self.assertEqual(ran.returncode, interp.returncode, ran.stderr[-300:])
            self.assertEqual(ran.stdout, interp.stdout)
            self.assertEqual(ran.stdout, "42\n")

    def test_aot_three_way_fuzz_stays_on_native_primitives(self) -> None:
        import random

        driver_dir = ROOT / "tests" / "fuzz" / "drivers"
        if str(driver_dir) not in sys.path:
            sys.path.insert(0, str(driver_dir))
        import fuzz_aot_three_way as fuzz

        native = fuzz.native_names(ROOT)
        self.assertIn("display", native)
        self.assertNotIn("eval", native)
        rng = random.Random(5565)
        for index in range(20):
            category = fuzz.CATEGORIES[index % len(fuzz.CATEGORIES)]
            source, defined = fuzz.generate(category, rng, native)
            self.assertEqual(fuzz.foreign_heads(source, native, defined), [], source)
        source = "(display 1)\n(display MARK)\n(newline)\n"
        shrunk = fuzz.shrink(source, lambda text: "MARK" in text)
        self.assertIn("MARK", shrunk)
        self.assertNotIn("(display 1)", shrunk)
        self.assertEqual(fuzz.classify("recursion"), "recursion")
        self.assertEqual(fuzz.classify("other"), "unclassified")
        with tempfile.TemporaryDirectory() as temp:
            path = fuzz.archive(Path(temp), "other", 1, 0, "(display 1)\n", "stdout\n")
            self.assertEqual(path.parent.name, "unclassified")
            self.assertTrue(path.is_file())
            self.assertIn("stdout", path.with_suffix(".diff").read_text())
        nightly = (ROOT / ".github" / "workflows" / "nightly.yml").read_text()
        ci = (ROOT / ".github" / "workflows" / "ci.yml").read_text()
        self.assertIn("fuzz_aot_three_way.py", nightly)
        self.assertNotIn("fuzz_aot_three_way.py", ci)


if __name__ == "__main__":
    if "--three-way" in sys.argv:
        report, failed = three_way_report()
        print("\n".join(report))
        if failed:
            print("\n".join(failed))
        sys.exit(1 if failed else 0)
    unittest.main()
