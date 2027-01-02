#!/usr/bin/env python3
"""REPL pty / pipe regression checklist for v0.3.19 (#6274).

Runs the REPL entry points and interaction checklist against the current
binary.  Cases marked `known_gap` document behavior that a W1/W2/W3 issue
turns green; a passing known-gap case prints FIXED so its marker can be
removed.  Default mode fails only on non-gap failures (baseline mode);
`--strict` fails while any known gap remains (W4 acceptance).

Usage:
  python3 tests/python/repl_pty_checklist.py [--strict] [AURA_BIN]
"""

from __future__ import annotations

import contextlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from collections.abc import Callable, Iterator, Sequence
from dataclasses import dataclass
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_AURA = ROOT / "build" / "aura"

ANSI_RE = re.compile(r"\x1b\[[0-9;?]*[A-Za-z]|\x1b\][^\x07]*\x07|\x1b[()][A-Za-z0-9]")
VALUE_RE = re.compile(r'"value"\s+"((?:\\.|[^"])*)"')


class CheckFailed(Exception):
    pass


def require(cond: bool, msg: str) -> None:
    if not cond:
        raise CheckFailed(msg)


def plain(text: str) -> str:
    return ANSI_RE.sub("", text).replace("\r", "")


def _aura_bin() -> Path:
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        return Path(sys.argv[1]).resolve()
    env_bin = os.environ.get("AURA_BIN", "").strip()
    if env_bin:
        return Path(env_bin)
    build_dir = os.environ.get("AURA_BUILD_DIR", "").strip()
    if build_dir:
        p = Path(build_dir)
        return p / "aura" if p.is_absolute() else ROOT / p / "aura"
    return DEFAULT_AURA


AURA = _aura_bin()


def _base_env(home: Path, xdg: Path) -> dict[str, str]:
    env = os.environ.copy()
    env["TERM"] = "xterm"
    env["HOME"] = str(home)
    env["XDG_RUNTIME_DIR"] = str(xdg)
    env.setdefault("AURA_RUNTIME_DIR", str(ROOT))
    if not env.get("AURA_SANDBOX", "").strip():
        env["AURA_SANDBOX"] = "off"
    if not env.get("AURA_PIPELINE_STRICT", "").strip():
        env["AURA_PIPELINE_STRICT"] = "0"
    env.pop("AURA_PRESET", None)
    return env


def drain(child, *, timeout: float = 6.0, quiet: float = 0.25) -> str:
    import pexpect

    out = ""
    deadline = time.monotonic() + timeout
    last = time.monotonic()
    while time.monotonic() < deadline:
        try:
            chunk = child.read_nonblocking(4096, timeout=0.05)
            if chunk:
                out += chunk
                last = time.monotonic()
        except pexpect.TIMEOUT:
            if out and time.monotonic() - last >= quiet:
                break
        except pexpect.EOF:
            out += "<EOF>"
            break
    return out


@contextlib.contextmanager
def repl_session(
    extra_args: Sequence[str] = (),
    *,
    use_repl: bool = True,
    term: str = "xterm",
    home: Path | None = None,
) -> Iterator[object]:
    import pexpect

    owned_home = None
    if home is None:
        owned_home = tempfile.mkdtemp(prefix="aura-repl-pty-home-")
        home = Path(owned_home)
    xdg = tempfile.mkdtemp(prefix="aura-repl-pty-xdg-")
    env = _base_env(home, Path(xdg))
    env["TERM"] = term
    args: list[str] = []
    if use_repl:
        args.extend(["repl", "--quiet", "--preset", "dev"])
    args.extend(extra_args)
    child = pexpect.spawn(str(AURA), args, cwd=str(ROOT), env=env, encoding="utf-8", timeout=5, dimensions=(60, 200))
    child.delaybeforesend = 0.02
    try:
        drain(child)
        yield child
    finally:
        with contextlib.suppress(Exception):
            child.close(force=True)
        shutil.rmtree(xdg, ignore_errors=True)
        if owned_home is not None:
            shutil.rmtree(owned_home, ignore_errors=True)


def send(child, text: str) -> str:
    child.send(text + "\r")
    return plain(drain(child))


def send_raw(child, text: str) -> str:
    child.send(text)
    return drain(child)


def pipe_run(args: Sequence[str], stdin: str, *, home: Path | None = None) -> subprocess.CompletedProcess[str]:
    owned = None
    if home is None:
        owned = tempfile.mkdtemp(prefix="aura-repl-pipe-home-")
        home = Path(owned)
    xdg = tempfile.mkdtemp(prefix="aura-repl-pipe-xdg-")
    try:
        return subprocess.run(
            [str(AURA), *args],
            cwd=str(ROOT),
            env=_base_env(home, Path(xdg)),
            input=stdin,
            capture_output=True,
            text=True,
            timeout=20,
        )
    finally:
        shutil.rmtree(xdg, ignore_errors=True)
        if owned is not None:
            shutil.rmtree(owned, ignore_errors=True)


def write_demo(directory: Path) -> Path:
    path = directory / "demo.aura"
    path.write_text("(define price 10)\n(define (total n) (* price n))\n", encoding="utf-8")
    return path


def record_value(line: str) -> str:
    m = VALUE_RE.search(line)
    if not m:
        return ""
    try:
        return json.loads('"' + m.group(1) + '"')
    except ValueError:
        return m.group(1)


def result_lines(text: str) -> list[str]:
    return [ln for ln in text.splitlines() if ln.startswith("- : ")]


# ── Entry points ────────────────────────────────────────────────────────
def case_tty_bare_entry() -> None:
    with repl_session(use_repl=False) as ch:
        out = send(ch, "(+ 1 2)")
        require("- : Int = 3" in out, f"bare aura REPL did not return '- : Int = 3': {out[-200:]!r}")


def case_tty_repl_entry() -> None:
    with repl_session() as ch:
        out = send(ch, "(map (lambda (x) (+ x 1)) (list 1 2 3))")
        require("(2 3 4)" in out, f"aura repl did not evaluate map lambda: {out[-200:]!r}")


def case_tty_repl_file_entry() -> None:
    with tempfile.TemporaryDirectory() as td:
        demo = write_demo(Path(td))
        with repl_session([str(demo)]) as ch:
            out = send(ch, "(total 3)")
            require("30" in out, f"aura repl FILE did not preload demo: {out[-200:]!r}")


def case_pipe_repl_entries() -> None:
    p = pipe_run(["repl", "--quiet", "--preset", "dev"], "(+ 1 2)\n")
    require(p.returncode == 0, f"pipe repl rc={p.returncode}: {p.stderr[-200:]!r}")
    lines = [ln for ln in p.stdout.splitlines() if ln.strip()]
    require(len(lines) == 1 and lines[0].startswith("(hash "), f"expected one record: {lines!r}")
    for field in ('"status" "ok"', '"type"', '"wrote"', '"focus"'):
        require(field in lines[0], f"record missing {field}: {lines[0]!r}")
    require(record_value(lines[0]) == "3", f"pipe value != 3: {lines[0]!r}")
    with tempfile.TemporaryDirectory() as td:
        demo = write_demo(Path(td))
        p = pipe_run(["repl", "--quiet", "--preset", "dev", str(demo)], "(total 3)\n")
        require(p.returncode == 0, f"pipe repl FILE rc={p.returncode}")
        out_lines = [ln for ln in p.stdout.splitlines() if ln.strip()]
        require(any(record_value(ln) == "30" for ln in out_lines), f"pipe repl FILE value != 30: {out_lines!r}")


# ── Continuation / Ctrl-C ───────────────────────────────────────────────
def case_tty_continuation() -> None:
    with repl_session() as ch:
        out1 = send(ch, "(+ 1")
        require(".. " in out1, f"continuation prompt missing: {out1[-120:]!r}")
        out2 = send(ch, "2)")
        require("- : Int = 3" in out2, f"continuation eval failed: {out2[-200:]!r}")


def case_tty_ctrl_c_recovers() -> None:
    with repl_session() as ch:
        send(ch, "(+ 1")
        send_raw(ch, "\x03")
        out = send(ch, "(+ 2 3)")
        require("- : Int = 5" in out, f"Ctrl-C did not drop phrase and recover: {out[-200:]!r}")


def case_tty_continuation_directive() -> None:
    with repl_session() as ch:
        send(ch, "(+ 1")
        out = send(ch, ":type map")
        lower = out.lower()
        executable = "- :" in out or "->" in out
        abandon = any(word in lower for word in ("abandon", "cancel", "ctrl-c", "discard", "abort"))
        require(executable or abandon, f"directive inside continuation gave no result or abandon hint: {out[-160:]!r}")


def case_pipe_multiline_phrase() -> None:
    p = pipe_run(["repl", "--quiet", "--preset", "dev"], "(+ 1\n2)\n")
    lines = [ln for ln in p.stdout.splitlines() if ln.strip()]
    require(
        len(lines) == 1 and lines[0].startswith('(hash "status" "ok"') and record_value(lines[0]) == "3",
        f"pipe multiline phrase should be one ok record with value 3: {lines!r}",
    )


def case_tty_history_multiline() -> None:
    with repl_session() as ch:
        send(ch, "(define (add1 x)")
        send(ch, "  (+ x 1))")
        up = plain(send_raw(ch, "\x1b[A"))
        require("pasted lines" not in up, f"multiline history folded into placeholder: {up[-160:]!r}")
        require("(define (add1 x)" in up and "(+ x 1)" in up, f"recalled phrase not editable: {up[-160:]!r}")


# ── Completion ──────────────────────────────────────────────────────────
def case_tty_completion_lists() -> None:
    with repl_session() as ch:
        out = plain(send_raw(ch, "make-\t"))
        require("\n" in out, f"completion replaced inline without listing candidates: {out[-160:]!r}")
        names = set(re.findall(r"make-[a-z-]+", out))
        require(len(names) >= 2, f"completion listed fewer than two candidates: {sorted(names)!r}")


def case_tty_completion_session_binding() -> None:
    with repl_session() as ch:
        send(ch, "(define (sq x) (* x x))")
        out = plain(send_raw(ch, "sq\t"))
        require("sqrt" not in out, f"session binding sq was replaced by primitive sqrt: {out[-120:]!r}")


# ── Printing ────────────────────────────────────────────────────────────
def case_tty_print_values() -> None:
    with repl_session() as ch:
        checks = [
            ("(quote (a b))", "(a b)"),
            ("(vector 1 2 3)", "#(1 2 3)"),
            ("(make-vector 3 0)", "#(0 0 0)"),
            ("(values 1 2)", "#(values 1 2)"),
        ]
        for src, want in checks:
            out = send(ch, src)
            require(want in out and "<symbol[" not in out and "<vector[" not in out, f"{src} printed {out[-160:]!r}")
        send(ch, '(define h (hash "a" 1 "b" 2))')
        out = send(ch, "h")
        require("<hash[2]>" in out or ("<hash[" not in out and "hash" in out), f"hash printed {out[-160:]!r}")


def case_pipe_value_print_parity() -> None:
    p = pipe_run(
        ["repl", "--quiet", "--preset", "dev"],
        "(quote (a b))\n(vector 1 2 3)\n(values 1 2)\n",
    )
    lines = [ln for ln in p.stdout.splitlines() if ln.strip()]
    want = ["(a b)", "#(1 2 3)", "#(values 1 2)"]
    got = [record_value(ln) for ln in lines]
    require(got == want, f"pipe record values {got!r} != {want!r}")


def case_tty_print_char_and_multiform() -> None:
    with repl_session() as ch:
        char_out = send(ch, "#\\a")
        require("- : Int = 97" not in char_out and "#\\a" in char_out, f"char printed as int: {char_out[-160:]!r}")
        multi_out = send(ch, "(+ 1 2) (+ 3 4)")
        results = result_lines(multi_out)
        require(
            len(results) >= 2 or "only last" in multi_out.lower(),
            f"multi-form line dropped results: {multi_out[-200:]!r}",
        )


def case_tty_print_truncation() -> None:
    with repl_session() as ch:
        out = send(ch, "(range 0 200)")
        truncated = "..." in out or "more" in out
        require(truncated, f"long result not truncated: {len(out)} bytes")
        cfg = send(ch, ":print length 5")
        require("REPL commands:" not in cfg, f":print command not implemented: {cfg[-160:]!r}")
        out2 = send(ch, "(range 0 20)")
        require(
            "..." in out2 or "more" in out2 or len(out2) < 300,
            f":print length 5 did not shorten output: {out2[-160:]!r}",
        )


def case_tty_print_custom_printer() -> None:
    with repl_session() as ch:
        send(ch, '(define (show-int v) (string-append "INT(" (number->string v) ")"))')
        install = send(ch, ":printer Int show-int")
        require("REPL commands:" not in install, f":printer not implemented: {install[-160:]!r}")
        out = send(ch, "(+ 1 2)")
        require("INT(3)" in out, f"custom printer not used: {out[-160:]!r}")
        remove = send(ch, ":printer --remove Int")
        require("REPL commands:" not in remove, f":printer --remove not implemented: {remove[-160:]!r}")
        out2 = send(ch, "(+ 1 2)")
        require("INT(3)" not in out2 and "3" in out2, f"printer removal did not restore default: {out2[-160:]!r}")


# ── Types and map ───────────────────────────────────────────────────────
def case_tty_map_user_function() -> None:
    with repl_session() as ch:
        send(ch, "(define (sq x) (* x x))")
        out = send(ch, "(map sq (list 1 2 3))")
        require("(1 4 9)" in out and "uncalled function" not in out, f"REPL map sq: {out[-200:]!r}")


def case_pipe_map_user_function() -> None:
    p = pipe_run(
        ["repl", "--quiet", "--preset", "dev"],
        "(define (sq x) (* x x))\n(map sq (list 1 2 3))\n",
    )
    lines = [ln for ln in p.stdout.splitlines() if ln.strip()]
    require(
        len(lines) == 2 and record_value(lines[1]) == "(1 4 9)" and "uncalled function" not in p.stderr,
        f"pipe map sq: lines={lines!r} stderr={p.stderr[-160:]!r}",
    )


def case_tty_type_echo() -> None:
    with repl_session() as ch:
        define = send(ch, "(define (sq x) (* x x))")
        require("sq" in define and "Int -> Int" in define, f"define echo lacks name/signature: {define[-160:]!r}")
        call = send(ch, "(sq 7)")
        require("- : Int = 49" in call, f"call echo is not Int: {call[-160:]!r}")
        value_def = send(ch, "(define xs (list 1 2 3))")
        require(
            "xs" in value_def and "(List Int)" in value_def and "= (1 2 3)" in value_def,
            f"value define echo lacks name/type/value: {value_def[-200:]!r}",
        )
        fact_def = send(ch, "(define (fact n) (if (= n 0) 1 (* n (fact (- n 1)))))")
        require("fact" in fact_def and "Int -> Int" in fact_def, f"fact signature: {fact_def[-200:]!r}")
        fact_call = send(ch, "(fact 10)")
        require("- : Int = 3628800" in fact_call, f"fact call echo: {fact_call[-160:]!r}")


def case_tty_type_command() -> None:
    with repl_session() as ch:
        std = send(ch, ":type string-join")
        std_result = result_lines(std)
        require(
            any("->" in ln for ln in std_result),
            f"std export :type lacks signature: {std[-160:]!r}",
        )
        send(ch, "(define (dbl (x : Int)) : Int (* x 2))")
        annotated = send(ch, ":type dbl")
        require("Int -> Int" in annotated, f"annotated define :type lacks signature: {annotated[-160:]!r}")
        send(ch, "(: opt (-> Int Int))")
        annotated_opt = send(ch, ":type opt")
        require("Int -> Int" in annotated_opt, f"(: opt ...) :type lacks signature: {annotated_opt[-160:]!r}")
        expr_type = send(ch, ":type (dbl 3)")
        require("- : Int" in expr_type, f":type expression not concrete: {expr_type[-160:]!r}")
        undef = send(ch, ":type no-such-name")
        require("undefined" in undef.lower() and "Any" not in undef, f"undefined :type: {undef[-160:]!r}")


# ── Commands ────────────────────────────────────────────────────────────
def case_tty_commands_help() -> None:
    with repl_session() as ch:
        out = send(ch, ":help")
        missing = [c for c in (":undo", ":redo", ":at", ":context") if c not in out]
        require(not missing, f":help omits {missing}: {out[-300:]!r}")


def case_tty_commands_unknown() -> None:
    with repl_session() as ch:
        out = send(ch, ":wat")
        lower = out.lower()
        require(
            "unknown" in lower and "hint" in lower and "REPL commands:" not in out, f":wat printed help: {out[-200:]!r}"
        )


def case_tty_commands_hash_and_time() -> None:
    with tempfile.TemporaryDirectory() as td:
        demo = write_demo(Path(td))
        with repl_session() as ch:
            out = send(ch, f'#use "{demo}"')
            require("error" not in out.lower() and "loaded" in out.lower(), f"#use failed: {out[-200:]!r}")
            timed = send(ch, "#time (+ 1 2)")
            require(
                "3" in timed and re.search(r"\d+(?:\.\d+)?\s*(?:ms|us|s)\b", timed),
                f"#time lacks 3 + timing: {timed[-160:]!r}",
            )


# ── Live code / reload ──────────────────────────────────────────────────
def case_tty_load_ws_src() -> None:
    with tempfile.TemporaryDirectory() as td:
        demo = write_demo(Path(td))
        with repl_session() as ch:
            send(ch, f":load {demo}")
            ws = send(ch, ":ws")
            require("total" in ws, f":ws missing total: {ws[-160:]!r}")
            require("(not live)" not in ws, f":ws marks callable total not live: {ws[-160:]!r}")
            src = send(ch, ":src price")
            require("(define price 10)" in src, f":src price = {src[-160:]!r}")


def case_tty_reload_timing_radius() -> None:
    with tempfile.TemporaryDirectory() as td:
        demo = write_demo(Path(td))
        with repl_session() as ch:
            send(ch, f":load {demo}")
            demo.write_text(
                "(define price 10)\n(define (total n) (* price n 2))\n(define extra 1)\n",
                encoding="utf-8",
            )
            out = send(ch, ":reload")
            require(re.search(r"\d+(?:\.\d+)?\s*ms", out), f":reload has no elapsed ms: {out[-200:]!r}")
            require("total" in out and "extra" in out, f":reload lacks affected names: {out[-200:]!r}")


def case_tty_reload_live_drift() -> None:
    with tempfile.TemporaryDirectory() as td:
        demo = write_demo(Path(td))
        with repl_session() as ch:
            send(ch, f":load {demo}")
            send(ch, '(set-code "(define price 10)\\n(define (total n) (* price n 2))")')
            send(ch, "(eval-current)")
            live = send(ch, "(total 3)")
            require("60" in live, f"set-code drift setup failed: {live[-160:]!r}")
            out = send(ch, ":reload")
            lower = out.lower()
            hinted = any(w in lower for w in ("live", "drift", "mismatch", "re-align", "realign"))
            after = send(ch, "(total 3)")
            realigned = "30" in after and "60" not in after
            require(hinted or realigned, f":reload ignored live drift: {out[-200:]!r} / {after[-120:]!r}")


def case_tty_propose_keep_rollback() -> None:
    with tempfile.TemporaryDirectory() as td:
        demo = write_demo(Path(td))
        with repl_session() as ch:
            send(ch, f":load {demo}")
            send(ch, ":gate #t")
            out = send(ch, ':propose total "(define (total n) (* price n 2))"')
            require("KEEP" in out, f":propose did not KEEP: {out[-200:]!r}")
            call = send(ch, "(total 3)")
            require("60" in call, f"KEEP did not apply: {call[-160:]!r}")
            send(ch, ":gate #f")
            rollback = send(ch, ':propose total "(define (total n) (* price n 3))"')
            require("ROLLBACK" in rollback, f":gate #f did not ROLLBACK: {rollback[-200:]!r}")
            restored = send(ch, "(total 3)")
            require("60" in restored, f"ROLLBACK did not restore live: {restored[-160:]!r}")


# ── Pipe records / :ask ─────────────────────────────────────────────────
def case_pipe_directive_records() -> None:
    p = pipe_run(["repl", "--quiet", "--preset", "dev"], ":type map\n(+ 1 2)\n")
    lines = [ln for ln in p.stdout.splitlines() if ln.strip()]
    require(
        len(lines) == 2 and all(ln.startswith("(hash ") for ln in lines), f"pipe directive is not a record: {lines!r}"
    )
    require('"status" "ok"' in lines[0], f"pipe directive record not ok: {lines[0]!r}")


def case_tty_ask_without_focus() -> None:
    with repl_session() as ch:
        out = send(ch, ':ask "define double"')
        require(
            ":focus" in out or "hint" in out.lower(), f":ask without focus gives no actionable hint: {out[-160:]!r}"
        )


@dataclass(frozen=True)
class Case:
    name: str
    area: str
    issue: str
    known_gap: str | None
    run: Callable[[], None]


CASES: tuple[Case, ...] = (
    Case("tty_bare_entry", "entry", "6274", None, case_tty_bare_entry),
    Case("tty_repl_entry", "entry", "6274", None, case_tty_repl_entry),
    Case("tty_repl_file_entry", "entry", "6274", None, case_tty_repl_file_entry),
    Case("pipe_repl_entries", "entry", "6274", None, case_pipe_repl_entries),
    Case("tty_continuation", "continuation", "6274", None, case_tty_continuation),
    Case("tty_ctrl_c_recovers", "continuation", "6274", None, case_tty_ctrl_c_recovers),
    Case("tty_continuation_directive", "continuation", "6280", "6280", case_tty_continuation_directive),
    Case("pipe_multiline_phrase", "continuation", "6280", "6280", case_pipe_multiline_phrase),
    Case("tty_history_multiline", "history", "6280", "6280", case_tty_history_multiline),
    Case("tty_completion_lists", "completion", "6280", "6280", case_tty_completion_lists),
    Case("tty_completion_session_binding", "completion", "6280", "6280", case_tty_completion_session_binding),
    Case("tty_print_values", "printing", "6275", None, case_tty_print_values),
    Case("pipe_value_print_parity", "printing", "6275", None, case_pipe_value_print_parity),
    Case("tty_print_char_and_multiform", "printing", "6278", "6278", case_tty_print_char_and_multiform),
    Case("tty_print_truncation", "printing", "6278", "6278", case_tty_print_truncation),
    Case("tty_print_custom_printer", "printing", "6278", "6278", case_tty_print_custom_printer),
    Case("tty_map_user_function", "eval", "6276", None, case_tty_map_user_function),
    Case("pipe_map_user_function", "eval", "6276", None, case_pipe_map_user_function),
    Case("tty_type_echo", "types", "6277", None, case_tty_type_echo),
    Case("tty_type_command", "types", "6277", None, case_tty_type_command),
    Case("tty_commands_help", "commands", "6279", "6279", case_tty_commands_help),
    Case("tty_commands_unknown", "commands", "6279", "6279", case_tty_commands_unknown),
    Case("tty_commands_hash_and_time", "commands", "6279", "6279", case_tty_commands_hash_and_time),
    Case("tty_load_ws_src", "live-code", "6282", "6282", case_tty_load_ws_src),
    Case("tty_reload_timing_radius", "live-code", "6282", "6282", case_tty_reload_timing_radius),
    Case("tty_reload_live_drift", "live-code", "6282", "6282", case_tty_reload_live_drift),
    Case("tty_propose_keep_rollback", "live-code", "6274", None, case_tty_propose_keep_rollback),
    Case("pipe_directive_records", "pipe-protocol", "6285", "6285", case_pipe_directive_records),
    Case("tty_ask_without_focus", "ai", "6286", "6286", case_tty_ask_without_focus),
)


def main(argv: list[str] | None = None) -> int:
    global AURA
    args = list(sys.argv[1:] if argv is None else argv)
    strict = "--strict" in args
    args = [a for a in args if a != "--strict"]
    if args:
        AURA = Path(args[0]).resolve()
    if not AURA.is_file():
        print(f"repl_pty_checklist: missing aura binary {AURA} (build first)", file=sys.stderr)
        return 2
    try:
        import pexpect  # noqa: F401
    except ImportError:
        print("repl_pty_checklist: pexpect missing (pip install -r requirements-dev.txt)", file=sys.stderr)
        return 2

    t0 = time.monotonic()
    passed = 0
    failed: list[tuple[str, str]] = []
    gaps: list[tuple[str, str]] = []
    fixed: list[str] = []
    for case in CASES:
        try:
            case.run()
        except CheckFailed as exc:
            if case.known_gap:
                gaps.append((case.name, str(exc)))
                print(f"GAP   {case.name:<34} [{case.area}] #{case.known_gap}: {exc}")
            else:
                failed.append((case.name, str(exc)))
                print(f"FAIL  {case.name:<34} [{case.area}]: {exc}")
        except Exception as exc:  # noqa: BLE001 - report harness errors as failures
            if case.known_gap:
                gaps.append((case.name, f"{type(exc).__name__}: {exc}"))
                print(f"GAP   {case.name:<34} [{case.area}] #{case.known_gap}: {type(exc).__name__}: {exc}")
            else:
                failed.append((case.name, f"{type(exc).__name__}: {exc}"))
                print(f"FAIL  {case.name:<34} [{case.area}]: {type(exc).__name__}: {exc}")
        else:
            passed += 1
            if case.known_gap:
                fixed.append(case.name)
                print(f"FIXED {case.name:<34} [{case.area}] (remove known_gap #{case.known_gap} marker)")
            else:
                print(f"PASS  {case.name:<34} [{case.area}]")

    elapsed = time.monotonic() - t0
    print(
        f"\nrepl checklist: {passed}/{len(CASES)} pass, {len(gaps)} known gap(s), "
        f"{len(failed)} failure(s), {len(fixed)} fixed known gap(s) in {elapsed:.1f}s"
    )
    if failed:
        print("unexpected failures:", ", ".join(name for name, _ in failed), file=sys.stderr)
        return 1
    if strict and gaps:
        print("strict: known gaps remain: " + ", ".join(name for name, _ in gaps), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
