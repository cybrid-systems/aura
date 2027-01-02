#!/usr/bin/env python3
"""Prevent compiler-cached TLS addresses from crossing a fiber migration.

GCC may compute a thread_local address before a yield and reuse it after the
fiber resumes on another worker. Fiber code must save the fiber identity in a
local before suspending, and core rebinding must happen out of line.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "scripts" / "coverage" / "checks"))
from _source_scan import source_block_after  # noqa: E402

TOKEN = re.compile(
    r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\])*"|'
    r"'(?:\\.|[^'\\\n])*'",
    re.S,
)
YIELD = re.compile(r"\b(?:Fiber\s*::\s*yield|fiber_sleep_ms|gate_park_ms)\s*\(")
DIRECT_SWITCH = re.compile(r"(?<![\w])(?::::?)?(?:swapcontext|aura_fiber_switch)\s*\(")
CORE_TLS = re.compile(r"\b(?:g_current_fiber|g_worker_ctx)\b")
SUFFIXES = {".cpp", ".cc", ".h", ".hh", ".hpp", ".ixx", ".inc", ".cppm"}


def scrub(text: str) -> str:
    return TOKEN.sub(lambda m: re.sub(r"[^\n]", " ", m.group(0)), text)


KEYWORDS = {
    "char",
    "int",
    "long",
    "short",
    "unsigned",
    "signed",
    "bool",
    "void",
    "auto",
    "const",
    "constexpr",
    "static",
    "inline",
    "extern",
    "volatile",
    "struct",
    "class",
    "typename",
    "float",
    "double",
    "wchar_t",
    "char8_t",
    "char16_t",
    "char32_t",
    "thread_local",
    "size_t",
    "std",
}


def tls_pattern(sources: dict[str, str]) -> re.Pattern[str]:
    names = {
        "g_current_fiber",
        "g_worker_ctx",
        "g_host_eval_c_stack_depth",
        "g_host_env_lookup_depth",
        "t_fiber_stack_tls",
        "g_recv_boundary_reject_window",
    }
    for path, code in sources.items():
        if not path.startswith(("src/serve/", "src/offload/", "src/orch/", "src/gc/")):
            continue
        for m in re.finditer(r"\b(?:thread_local|__thread)\b([^;{}=]*)", code):
            decl = m.group(1)
            if "(" in decl or len(decl) > 300:
                continue
            # Remove template arguments and array dimensions before taking
            # the declared identifier.
            prev = None
            while prev != decl:
                prev = decl
                decl = re.sub(r"<[^<>]*>|\[[^\[\]]*\]", "", decl)
            ids = re.findall(r"[A-Za-z_]\w*", decl)
            if ids and ids[-1] not in KEYWORDS and len(ids) >= 1:
                # Require a type preceding the variable name.
                full = m.group(1)
                original_ids = re.findall(r"[A-Za-z_]\w*", full)
                if len(original_ids) >= 2 and ids[-1] not in KEYWORDS:
                    names.add(ids[-1])
    return re.compile(r"\b(?:" + "|".join(sorted(map(re.escape, names))) + r")\b")


def enclosing(code: str, pos: int, pairs: list[tuple[int, int]]) -> list[tuple[int, int]]:
    return [(a, b) for a, b in pairs if a < pos < b]


def scopes(code: str) -> list[tuple[int, int]]:
    stack: list[int] = []
    out: list[tuple[int, int]] = []
    for m in re.finditer(r"[{}]", code):
        if m.group() == "{":
            stack.append(m.start())
        elif stack:
            out.append((stack.pop(), m.start()))
    return sorted(out)


def header(code: str, brace: int) -> str:
    depth = 0
    i = brace - 1
    while i >= 0:
        ch = code[i]
        if ch == ")":
            depth += 1
        elif ch == "(":
            depth -= 1
        elif ch in "{}" or (ch == ";" and depth <= 0):
            break
        i -= 1
    return code[i + 1 : brace]


def scope_kind(h: str) -> str:
    # Preprocessor lines preceding a declaration are not part of its syntax.
    lines = [x for x in h.splitlines() if not x.lstrip().startswith("#")]
    h = "\n".join(lines).strip()
    first = re.match(r"[A-Za-z_]\w*", h)
    word = first.group() if first else ""
    if not h:
        return "block"
    if word in ("for", "while", "do"):
        return "loop"
    if word in ("if", "else", "switch", "case", "catch", "try", "default"):
        return "control"
    if word == "namespace" or re.search(r"\bnamespace\b", h) and "(" not in h:
        return "namespace"
    if "]" in h or ")" in h:
        return "function"
    return "block"


def check_file(path: str, text: str, tls: re.Pattern[str]) -> list[str]:
    code = scrub(text)
    errors: set[str] = set()

    def fail(pos: int, msg: str) -> None:
        line = code.count("\n", 0, pos) + 1
        errors.add(f"{path}:{line}: {msg}")

    def report_tls(a: int, b: int, pattern: re.Pattern[str] = tls) -> None:
        for t in pattern.finditer(code, a, b):
            fail(
                t.start(),
                f"{t.group()} accessed across a fiber suspension; "
                "capture the value before suspending or use an out-of-line accessor",
            )

    if path != "src/serve/fiber.cpp":
        for m in re.finditer(r"(?<![\w])(?:swapcontext|aura_fiber_switch|setcontext)\s*\(", code):
            fail(m.start(), "fiber context switches must stay centralized in src/serve/fiber.cpp")

    pairs = scopes(code)
    children: dict[int, list[tuple[int, int]]] = {}
    # All nested blocks, keyed by containing block.
    stack: list[tuple[int, int]] = []
    for block in pairs:
        while stack and not (stack[-1][0] < block[0] < stack[-1][1]):
            stack.pop()
        if stack:
            children.setdefault(stack[-1][0], []).append(block)
        stack.append(block)

    def nested(a: int, pos: int) -> bool:
        return any(x < pos < z for x, z in children.get(a, ()))

    for y in YIELD.finditer(code):
        chain = enclosing(code, y.start(), pairs)
        # Inspect the rest of each enclosing block, including outer blocks
        # after the yield block closes.
        line_start = code.rfind("\n", 0, y.start()) + 1
        prefix = code[line_start : y.start()].strip()
        if prefix and re.fullmatch(r"(?:(?:inline|static|constexpr)\s+)*(?:void|auto)", prefix):
            continue
        end_switch = code.find(";", y.end())
        if end_switch < 0:
            end_switch = y.end()
        cursor = end_switch + 1
        for a, b in reversed(chain):
            exit_at = None
            for ex in re.finditer(r"\b(?:return|throw)\b", code[cursor:b]):
                pos = cursor + ex.start()
                if nested(a, pos):
                    continue
                before = code[a + 1 : pos].rstrip()
                if before.endswith(")") or re.search(r"\belse$", before):
                    # A brace-less conditional exit is not unconditional.
                    continue
                exit_at = pos
                break
            report_tls(cursor, exit_at if exit_at is not None else b)
            terminated = exit_at is not None
            h = header(code, a)
            kind = scope_kind(h)
            if kind == "loop":
                # Loop back-edge: the condition and body run again on resume.
                report_tls(max(0, a - len(h)), a)
                report_tls(a, y.start())
            cursor = b + 1
            if terminated or kind in ("function", "namespace"):
                break
            if kind == "control":
                # Skip mutually exclusive else / else-if branches.
                while True:
                    m = re.match(r"\s*else\b", code[cursor:])
                    if not m:
                        break
                    pos = cursor + m.end()
                    while pos < len(code) and code[pos].isspace():
                        pos += 1
                    if code.startswith("if", pos):
                        par = code.find("(", pos)
                        if par < 0:
                            break
                        depth = 0
                        q = par
                        while q < len(code):
                            if code[q] == "(":
                                depth += 1
                            elif code[q] == ")":
                                depth -= 1
                                if depth == 0:
                                    break
                            q += 1
                        pos = q + 1
                        while pos < len(code) and code[pos].isspace():
                            pos += 1
                    if pos < len(code) and code[pos] == "{":
                        blocks = [end for start, end in pairs if start == pos]
                        if blocks:
                            cursor = blocks[0] + 1
                            continue
                    break

    return sorted(errors)


def function(code: str, signature: str) -> tuple[int, str]:
    m = re.search(signature, code)
    if not m:
        return -1, ""
    return m.start(), source_block_after(code, m.end())


def check_core(sources: dict[str, str]) -> list[str]:
    path = "src/serve/fiber.cpp"
    code = scrub(sources.get(path, ""))
    errors: list[str] = []
    start, body = function(code, r"void\s+rebind_tls_after_swap\s*\([^)]*\)\s*noexcept")
    if start < 0 or not re.search(r"\[\[\s*gnu\s*::\s*noinline\s*\]\]\s*$", code[max(0, start - 80) : start]):
        errors.append(f"{path}: rebind_tls_after_swap must be [[gnu::noinline]]")

    for sig in [
        r"void\s+Fiber\s*::\s*yield\s*\(\s*\)",
        r"void\s+Fiber\s*::\s*yield\s*\(\s*YieldReason\s+\w+\s*\)",
        r"void\s+Fiber\s*::\s*yield_completion\s*\(",
    ]:
        start, body = function(code, sig)
        if start < 0 or not body:
            errors.append(f"{path}: missing switch function {sig}")
            continue
        switches = list(DIRECT_SWITCH.finditer(body))
        if not switches:
            errors.append(f"{path}: {sig} contains no context switch")
            continue
        first = switches[0].start()
        tail = body[first:]
        if CORE_TLS.search(tail):
            errors.append(f"{path}: {sig} accesses TLS directly after switching context")
        if "rebind_tls_after_swap(" not in tail:
            errors.append(f"{path}: {sig} must rebind TLS out of line after switching")

    start, body = function(code, r"void\s+Fiber\s*::\s*trampoline\s*\([^)]*\)")
    if start < 0 or "self->func_()" not in body:
        errors.append(f"{path}: Fiber::trampoline body call not found")
    else:
        tail = body[body.index("self->func_()") :]
        if CORE_TLS.search(tail) or "rebind_tls_after_swap(" not in tail:
            errors.append(f"{path}: Fiber::trampoline must rebind TLS out of line after the body")
    orch = scrub(sources.get("src/orch/agent_spawn.h", ""))
    if re.search(r"\bm?b\s*->\s*detach\s*\([^)]*\bg_current_fiber\b", orch) or re.search(
        r"->\s*detach\s*\(\s*(?:::)?(?:aura::)?(?:serve::)?g_current_fiber", orch
    ):
        errors.append("src/orch/agent_spawn.h: detach the mailbox using the fiber captured before the agent body")
    ev_path = "src/compiler/evaluator_eval_flat.cpp"
    if ev_path in sources:
        ev = scrub(sources[ev_path])
        start, body = function(ev, r"\bEvaluator\s*::\s*eval_flat_on_primitive\s*\(")
        if start < 0 or not body:
            errors.append(f"{ev_path}: missing eval_flat_on_primitive")
        else:
            marker = body.find("arg_fiber")
            loop = body.find("try_fast_call_arg(")
            # Only the primitive-argument function region matters; nested
            # definitions are absent here.
            tail = body[loop:] if loop >= 0 else body
            if marker < 0 or loop < 0 or marker > loop:
                errors.append(
                    f"{ev_path}: eval_flat_on_primitive must capture the current fiber before evaluating arguments"
                )
            guards = {
                "tls_fast_flat": r"(s*args_recursives*?s*fast_flat_current_threads*(s*)s*:s*tls_fast_flats*)",
                "tls_prim_call": r"args_recursives*?s*prim_call_cache_current_threads*(s*)s*:s*tls_prim_calls*;",
                "g_float_local_arm": r"(s*args_recursives*?s*float_local_arm_current_threads*(s*)s*:s*g_float_local_arms*)",
            }
            if re.search(r"g_current_fiber", tail):
                errors.append(
                    f"{ev_path}: eval_flat_on_primitive reads g_current_fiber after "
                    "argument evaluation can migrate the fiber"
                )
            for name, guard in guards.items():
                rest = re.sub(guard, " ", tail)
                if re.search(rf"{name}", rest):
                    errors.append(
                        f"{ev_path}: eval_flat_on_primitive accesses {name} directly "
                        "after potentially suspending arguments"
                    )
    return errors


RAII_SUSPEND = re.compile(r"\b(?:eval_flat\w*|Fiber\s*::\s*yield|fiber_sleep_ms|gate_park_ms)\s*\(")


def _decl_end(code: str, start: int) -> int:
    depth = 0
    j = start
    while j < len(code):
        ch = code[j]
        if ch in "<([":
            depth += 1
        elif ch in ">)]":
            depth -= 1
        elif depth <= 0 and ch in ";{=":
            break
        j += 1
    return j


def thread_local_names(sources: dict[str, str]) -> set[str]:
    names: set[str] = set()
    for text in sources.values():
        code = scrub(text)
        for m in re.finditer(r"\b(?:thread_local|__thread)\b", code):
            decl = code[m.end() : _decl_end(code, m.end())]
            if "(" in decl and ")" in decl and "[" not in decl:
                continue
            decl = re.sub(r"\[[^\]]*\]", "", re.sub(r"<[^<>]*>", "", decl))
            ids = re.findall(r"[A-Za-z_]\w*", decl)
            if len(ids) >= 2 and ids[-1] not in KEYWORDS and ids[-1] != "noexcept":
                names.add(ids[-1])
    return names


def _block_end(code: str, open_brace: int) -> int:
    depth = 0
    i = open_brace
    while i < len(code):
        if code[i] == "{":
            depth += 1
        elif code[i] == "}":
            depth -= 1
            if depth == 0:
                return i
        i += 1
    return len(code)


_LOCAL_DECL = re.compile(
    r"\b(?:auto|const|static|thread_local|[A-Za-z_]\w*(?:::\w+)*(?:\s*<[^;{}()]*>)?)"
    r"\s*[&*]*\s*([A-Za-z_]\w*)\s*(?:=[^=]|[;{,)])"
)


def tls_raii_guards(sources: dict[str, str]) -> dict[str, list[str]]:
    """RAII types whose constructor or destructor touches thread_local state."""
    tls = thread_local_names(sources)
    guards: dict[str, set[str]] = {}
    for text in sources.values():
        code = scrub(text)
        for m in re.finditer(r"\b(?:struct|class)\s+([A-Za-z_]\w*)\b[^;{}]*\{", code):
            name = m.group(1)
            body = code[m.end() : _block_end(code, m.end() - 1)]
            if ("~" + name) not in body:
                continue
            local = set(_LOCAL_DECL.findall(body)) | {name}
            local |= set(re.findall(r"[A-Za-z_]\w*", " ".join(re.findall(r"\(([^()]*)\)", body))))
            # Methods declared in the type are not TLS accesses.
            local |= set(re.findall(r"\b([A-Za-z_]\w*)\s*\(", body))
            hits = sorted(n for n in tls - local if re.search(rf"(?<![.\w])(?<!->){re.escape(n)}\b", body))
            if not hits:
                continue
            # Host-thread-only TLS: every access sits under a
            # g_current_fiber == nullptr test, so no fiber can migrate while
            # the guard holds it.
            if "g_current_fiber" in body and re.search(
                r"g_current_fiber\s*==\s*nullptr|nullptr\s*==\s*(?:aura::serve::)?g_current_fiber",
                body,
            ):
                continue
            guards.setdefault(name, set()).update(hits)
    return {k: sorted(v) for k, v in guards.items()}


def check_tls_raii_guards(sources: dict[str, str]) -> list[str]:
    guards = tls_raii_guards(sources)
    if not guards:
        return []
    decl = re.compile(
        r"(?<![\w:.>])(" + "|".join(map(re.escape, sorted(guards, key=len, reverse=True))) + r")\s+[A-Za-z_]\w*\s*[({]"
    )
    errors: list[str] = []
    for path, text in sources.items():
        if not path.startswith("src/"):
            continue
        code = scrub(text)
        for m in decl.finditer(code):
            guard = m.group(1)
            k = m.end()
            if code[m.end() - 1] == "{":
                k = _block_end(code, m.end() - 1) + 1
            elif code[m.end() - 1] == "(":
                depth = 1
                while k < len(code) and depth:
                    if code[k] == "(":
                        depth += 1
                    elif code[k] == ")":
                        depth -= 1
                    k += 1
                # A member function definition, not a guard object.
                if re.match(r"\s*(?:const\s*)?(?:noexcept\s*)?(?:override\s*)?\{", code[k:]):
                    continue
            depth = 0
            while k < len(code):
                if code[k] == "{":
                    depth += 1
                elif code[k] == "}":
                    if depth == 0:
                        break
                    depth -= 1
                k += 1
            hit = RAII_SUSPEND.search(code, m.end(), k)
            if hit:
                line = code.count("\n", 0, m.start()) + 1
                errors.append(
                    f"{path}:{line}: TLS RAII guard {guard} (touches "
                    f"{', '.join(guards[guard])}) is held across suspendable "
                    f"{hit.group(0).strip()}; keep the guard state in the fiber's "
                    "FiberContext"
                )
    return errors


def load(root: Path) -> dict[str, str]:
    sources: dict[str, str] = {}
    for p in (root / "src").rglob("*"):
        if p.is_file() and p.suffix in SUFFIXES:
            sources[p.relative_to(root).as_posix()] = p.read_text(encoding="utf-8", errors="replace")
    return sources


def run(sources: dict[str, str]) -> list[str]:
    relevant = {
        p: scrub(t)
        for p, t in sources.items()
        if ("Fiber::yield" in t or "fiber_sleep_ms" in t or "gate_park_ms" in t)
        or "Fiber :: yield" in t
        or "swapcontext" in t
        or "aura_fiber_switch" in t
        or "setcontext" in t
        or p.startswith(("src/serve/", "src/offload/", "src/orch/", "src/gc/"))
    }
    # Keep original text for later scanning; scrub is idempotent enough.
    tls = tls_pattern(relevant)
    errors = check_core(sources)
    errors.extend(check_tls_raii_guards(sources))
    for p, t in sources.items():
        if p in relevant and (
            "Fiber::yield" in t
            or "fiber_sleep_ms" in t
            or "gate_park_ms" in t
            or "swapcontext" in t
            or "aura_fiber_switch" in t
            or "setcontext" in t
        ):
            errors.extend(check_file(p, relevant[p], tls))
    return sorted(set(errors))


def self_test(sources: dict[str, str]) -> list[str]:
    failures: list[str] = []
    tls = tls_pattern({})
    bad = {
        "after": "void f() { Fiber::yield(); g_current_fiber = nullptr; }",
        "loop": "void f() { while (run()) { g_worker_ctx->x(); Fiber::yield(r); } }",
    }
    good = "void f() { auto* self = g_current_fiber; Fiber::yield(); self->x(); }"
    for name, text in bad.items():
        if not check_file("src/selftest.cpp", text, tls):
            failures.append(f"self-test: failed to detect {name} TLS access")
    if check_file("src/selftest.cpp", good, tls):
        failures.append("self-test: rejected migration-stable local")
    mutated = dict(sources)
    mutated["src/serve/fiber.cpp"] = re.sub(
        r"\[\[\s*gnu\s*::\s*noinline\s*\]\]\s*(void\s+rebind_tls_after_swap)",
        r"\1",
        sources.get("src/serve/fiber.cpp", ""),
    )
    if not check_core(mutated):
        failures.append("self-test: failed to detect inlinable TLS rebinding")
    return failures


def main() -> int:
    root = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else ROOT
    sources = load(root)
    errors = run(sources) + self_test(sources)
    for e in errors:
        print(e, file=sys.stderr)
    if errors:
        return 1
    print("fiber TLS migration check: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
