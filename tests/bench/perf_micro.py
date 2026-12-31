"""Hot-loop timings for #5721. Compile/load before reading the monotonic clock."""

import os
import subprocess
import tempfile
from pathlib import Path

from aot_c_faces import ROOT, bench_env, link_argv
from pause_bench import AURA

import wait_utils

PRIMITIVE = "(define (prim i acc) (if (= i 0) acc (prim (- i 1) (+ acc (abs (- 0 i))))))"
FFI = """
(require "std/ffi" all:)
(define libc (c-load "libc.so.6"))
(define c-abs (c-func libc "labs" "(Int) -> Int"))
(define (foreign i acc) (if (= i 0) acc (foreign (- i 1) (+ acc (c-abs (- 0 i))))))
"""
EXT = """
(require "std/ffi" all:)
(define img (ext:load "{so}" "bench"))
(define ext-id (ext:func img "id"))
(define (foreign i acc) (if (= i 0) acc (foreign (- i 1) (+ acc (ext-id (abs (- 0 i)))))))
"""


def timed_loop(name, count):
    return f"""
(define {name}-start (monotonic-ms))
(define {name}-sum ({name} {count} 0))
(display "LOOP {name} ") (display {name}-sum) (display " ")
(display (- (monotonic-ms) {name}-start)) (newline)
"""


def timings(command, expected, env):
    run = subprocess.run(command, env=env, capture_output=True, text=True, timeout=wait_utils.scaled_timeout(90))
    if run.returncode or "jit not available" in (run.stdout + run.stderr).lower():
        raise ValueError(f"{command[0]} failed ({run.returncode}): {run.stderr[-600:]}")
    result = {}
    for line in run.stdout.splitlines():
        if line.startswith("LOOP "):
            _, name, checksum, ms = line.split()
            if name not in expected or name in result:
                raise ValueError(f"unexpected or duplicate loop output: {line}")
            n = expected[name]
            if int(checksum) != n * (n + 1) // 2 or int(ms) <= 0:
                raise ValueError(f"invalid timing/checksum: {line}")
            result[name] = int(ms) / n
    if result.keys() != expected.keys():
        raise ValueError(f"missing loop timing: {run.stdout[-400:]}")
    return result


def measure_micro(pin_core, details):
    env = bench_env()
    env["AURA_PIPELINE_STRICT"] = "0"
    prefix = ["taskset", "-c", str(pin_core)] if pin_core is not None else []
    # 1M iterations keep the 1 ms monotonic clock quantization below 2% for
    # the native FFI loop (100k made one clock tick a ~17% speedup swing).
    n = 1_000_000
    aot_n = 2_000_000
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        prim, ffi, ext, src, binary = (root / x for x in ("prim.aura", "ffi.aura", "ext.aura", "prim.c", "prim"))
        ext_so = root / "ext.so"
        prim.write_text(PRIMITIVE + timed_loop("prim", n))
        ffi.write_text(FFI + PRIMITIVE + timed_loop("prim", n) + timed_loop("foreign", n))
        ext.write_text(EXT.format(so=ext_so) + PRIMITIVE + timed_loop("prim", n) + timed_loop("foreign", n))
        subprocess.run(
            [
                os.environ.get("CC", "cc"),
                "-shared",
                "-fPIC",
                "-O2",
                "-I",
                str(ROOT / "include"),
                str(ROOT / "tests" / "bench" / "ext_bench.c"),
                "-o",
                str(ext_so),
            ],
            check=True,
            capture_output=True,
            env=env,
            timeout=wait_utils.scaled_timeout(60),
        )
        interp = timings([*prefix, AURA, "--quiet", prim], {"prim": n}, env)
        jit = timings([*prefix, AURA, "--jit", "--quiet", prim], {"prim": n}, env)
        ffi_interp = timings([*prefix, AURA, "--quiet", "--grant", "ffi", ffi], {"prim": n, "foreign": n}, env)
        ffi_jit = timings([*prefix, AURA, "--jit", "--quiet", "--grant", "ffi", ffi], {"prim": n, "foreign": n}, env)
        ext_jit = timings(
            [*prefix, AURA, "--jit", "--quiet", "--preset", "dev", "--grant", "ffi", ext],
            {"prim": n, "foreign": n},
            env,
        )
        prim.write_text(PRIMITIVE + timed_loop("prim", aot_n))
        subprocess.run([AURA, "--emit-c", prim, src], check=True, env=env, timeout=wait_utils.scaled_timeout(60))
        subprocess.run(
            link_argv(os.environ.get("CC", "cc"), ["-O2"], src, binary),
            check=True,
            timeout=wait_utils.scaled_timeout(120),
        )
        aot = timings([*prefix, binary], {"prim": aot_n}, env)
    details["loop_ns_per_iteration"] = {
        "primitive_interp": interp["prim"] * 1e6,
        "primitive_jit": jit["prim"] * 1e6,
        "primitive_aot": aot["prim"] * 1e6,
        "ffi_interp": ffi_interp["foreign"] * 1e6,
        "ffi_jit": ffi_jit["foreign"] * 1e6,
        "ffi_jit_control": ffi_jit["prim"] * 1e6,
        "ext_jit": ext_jit["foreign"] * 1e6,
        "ext_jit_control": ext_jit["prim"] * 1e6,
    }
    return {
        "jit.primitive_speedup": interp["prim"] / jit["prim"],
        "jit.ffi_speedup": ffi_interp["foreign"] / ffi_jit["foreign"],
        "aot.speedup_over_jit": jit["prim"] / aot["prim"],
        "ffi.call_ratio": ffi_jit["foreign"] / ffi_jit["prim"],
        "ext.call_ratio": ext_jit["foreign"] / ext_jit["prim"],
    }
