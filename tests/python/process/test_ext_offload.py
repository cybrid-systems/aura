"""Process checks for the aura_ext thread contract.

BLOCKING primitives run on the offload pool, FIBER_AWARE ones park
through wait_fd, and cancel settles who owns arguments and results.
The case table is the runner contract. Issue numbers stay in the rows,
so this banner names no issue.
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

PROCESS_THEME = "aura ext"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 240
# wait_fd measures end-to-end wake latency against a 5 ms budget; run this
# theme after the parallel pool drains so host scheduling jitter cannot mask it.
PROCESS_SOLO = True
CASES = (
    (
        5702,
        "8 fibers x sleep_ms(200) finish in about 200 ms; heartbeat keeps ticking",
        "ExtOffload.test_blocking_runs_in_parallel",
    ),
    (
        5702,
        "string, float and handle results cross back from the pool",
        "ExtOffload.test_blocking_results",
    ),
    (
        5702,
        "cancel returns 'cancelled at once and finalizes the late handle",
        "ExtOffload.test_cancel_blocking",
    ),
    (
        5702,
        "wait_fd wakes on a pipe, times out, and is cancellable",
        "ExtOffload.test_wait_fd",
    ),
    (
        5702,
        "host offload() and script mode run inline correctly",
        "ExtOffload.test_script_mode_inline",
    ),
    (
        5950,
        "blocking handles resolved concurrently stay rooted under GC churn",
        "ExtOffload.test_blocking_handle_roots",
    ),
    (
        6164,
        "FIBER_AWARE wait_fd cross-worker resume preserves ext host binding for containers and bytes",
        "ExtOffload.test_fiber_aware_cross_worker_host_binding",
    ),
    (
        6165,
        "simultaneous string_data and bytes_view calls keep earlier views intact",
        "ExtOffload.test_multiple_string_views_no_overwrite",
    ),
)

_PRELUDE = """
(require "std/ffi" all:)
(define img (ext:load "{so}" "demo"))
(define sleep-ms (ext:func img "sleep_ms"))
(define slow-echo (ext:func img "slow_echo"))
(define slow-float (ext:func img "slow_float"))
(define slow-handle (ext:func img "slow_handle"))
(define finalized (ext:func img "finalized"))
(define pipe-open (ext:func img "pipe_open"))
(define pipe-poke (ext:func img "pipe_poke"))
(define wait-read (ext:func img "wait_read"))
(define offload-sum (ext:func img "offload_sum"))
(define (check label got expected)
  (if (equal? got expected)
      (display (string-append "PASS " label "\\n"))
      (begin
        (display (string-append "FAIL " label ": got=" (format "~a" got)
                                " expected=" (format "~a" expected) "\\n"))
        (error (string-append "check failed: " label)))))
"""


def _build_demo(dest: Path) -> None:
    cmd = ["gcc", "-shared", "-fPIC", "-O2", "-I", str(ROOT / "include")]
    cmd += [str(ROOT / "examples" / "aura-ext" / "demo.c"), "-o", str(dest)]
    built = subprocess.run(cmd, capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60))
    if built.returncode != 0:
        raise AssertionError(built.stderr)


def _run(work: Path, body: str, bench: bool = True, workers: int = 1) -> subprocess.CompletedProcess[str]:
    so = work / "demo.so"
    if not so.exists():
        _build_demo(so)
    path = work / "case.aura"
    path.write_text(_PRELUDE.replace("{so}", str(so)) + body)
    env = dict(os.environ)
    env.pop("AURA_PKG_INDEX", None)
    env["AURA_SANDBOX"] = "off"
    env["AURA_PIPELINE_STRICT"] = "0"
    env["AURA_OFFLOAD_THREADS"] = "8"
    if bench:
        args = ["--serve-async-bench", str(path), f"--worker-threads={workers}"]
    else:
        args = ["--quiet", "--preset", "dev", "--grant", "ffi", str(path)]
    return subprocess.run(
        [str(AURA_BIN), *args],
        cwd=work,
        env=env,
        capture_output=True,
        text=True,
        timeout=wait_utils.scaled_timeout(120),
    )


def _values(stdout: str) -> dict[str, str]:
    out: dict[str, str] = {}
    for line in stdout.splitlines():
        if line.startswith("VAL "):
            key, _, value = line[4:].partition("=")
            out[key] = value
    return out


class ExtOffload(unittest.TestCase):
    def _ok(self, proc: subprocess.CompletedProcess[str]) -> None:
        self.assertEqual(proc.returncode, 0, f"stdout:\n{proc.stdout}\nstderr:\n{proc.stderr[-1500:]}")
        self.assertNotIn("FAIL ", proc.stdout)
        self.assertIn("DONE", proc.stdout)

    def test_blocking_runs_in_parallel(self) -> None:
        body = """
(define ticks 0)
(define stop #f)
(define hb (fiber:spawn (lambda ()
  (while (not stop) (fiber:sleep 10) (set! ticks (+ ticks 1))) ticks)))
(fiber:sleep 30)
(define t0 (monotonic-ms))
(define ticks0 ticks)
(define fs (map (lambda (i) (fiber:spawn (lambda () (sleep-ms 200)))) (list 1 2 3 4 5 6 7 8)))
(for-each (lambda (f) (check "sleep-result" (fiber:join f) 0)) fs)
(define elapsed (- (monotonic-ms) t0))
(display (string-append "VAL elapsed=" (number->string elapsed) "\\n"))
(display (string-append "VAL ticks=" (number->string (- ticks ticks0)) "\\n"))
(set! stop #t)
(fiber:join hb)
(display "DONE\\n")
"""
        with tempfile.TemporaryDirectory() as td:
            proc = _run(Path(td), body)
            self._ok(proc)
            vals = _values(proc.stdout)
            elapsed = int(vals["elapsed"])
            ticks = int(vals["ticks"])
            print(f"elapsed_ms={elapsed} heartbeat_ticks={ticks}")
            # Serial would be 1600 ms. Parallel is about 200 ms; allow CI noise.
            self.assertLess(elapsed, 700, proc.stdout)
            self.assertGreaterEqual(elapsed, 190, proc.stdout)
            # 10 ms heartbeat over ~200 ms: it must keep running.
            self.assertGreaterEqual(ticks, 8, proc.stdout)

    def test_blocking_results(self) -> None:
        body = """
(define f1 (fiber:spawn (lambda () (slow-echo "hi" 20))))
(define f2 (fiber:spawn (lambda () (slow-float 20))))
(define f3 (fiber:spawn (lambda () (slow-handle 20))))
(check "echo" (fiber:join f1) "hi!")
(check "float" (fiber:join f2) 1.5)
(check "handle-not-error" (error? (fiber:join f3)) #f)
(check "echo-direct" (fiber:join (fiber:spawn (lambda () (slow-echo "abc" 0)))) "abc!")
(check "bad-args" (error? (fiber:join (fiber:spawn (lambda () (slow-echo 5 0))))) #t)
(display "DONE\\n")
"""
        with tempfile.TemporaryDirectory() as td:
            self._ok(_run(Path(td), body))

    def test_cancel_blocking(self) -> None:
        body = """
(define ch (channel:create 2))
(define f (fiber:spawn (lambda () (channel:send ch (slow-handle 300)))))
(fiber:sleep 50)
(define t0 (monotonic-ms))
(check "cancel-ok" (fiber:cancel f) #t)
(define got (channel:recv ch))
(define waited (- (monotonic-ms) t0))
(display (string-append "VAL waited=" (number->string waited) "\\n"))
(check "cancel-sym" got 'cancelled)
(fiber:join f)
(fiber:sleep 450)
(check "late-handle-finalized" (finalized) 1)
(display "DONE\\n")
"""
        with tempfile.TemporaryDirectory() as td:
            proc = _run(Path(td), body)
            self._ok(proc)
            self.assertLess(int(_values(proc.stdout)["waited"]), 150, proc.stdout)

    def test_wait_fd(self) -> None:
        body = """
(define rfd (pipe-open))
(define ch (channel:create 4))
(define waiter (fiber:spawn (lambda () (channel:send ch (wait-read rfd 2000)))))
(fiber:sleep 50)
(pipe-poke)
(define woke-us (channel:recv ch))
(fiber:join waiter)
(display (string-append "VAL woke_us=" (number->string woke-us) "\\n"))
(check "woke" (>= woke-us 0) #t)
(check "timeout" (fiber:join (fiber:spawn (lambda () (wait-read rfd 40)))) -2)
(define c (fiber:spawn (lambda () (channel:send ch (wait-read rfd 5000)))))
(fiber:sleep 30)
(define t0 (monotonic-ms))
(check "cancel-ok" (fiber:cancel c) #t)
(check "cancelled" (channel:recv ch) -3)
(define waited (- (monotonic-ms) t0))
(display (string-append "VAL cancel_ms=" (number->string waited) "\\n"))
(fiber:join c)
(display "DONE\\n")
"""
        with tempfile.TemporaryDirectory() as td:
            proc = _run(Path(td), body)
            self._ok(proc)
            vals = _values(proc.stdout)
            woke = int(vals["woke_us"])
            print(f"wait_fd_wake_us={woke} cancel_ms={vals['cancel_ms']}")
            # Target is < 1 ms; leave headroom for loaded CI hosts.
            self.assertLess(woke, 5000, proc.stdout)
            self.assertLess(int(vals["cancel_ms"]), 150, proc.stdout)

    def test_script_mode_inline(self) -> None:
        body = """
(check "sleep" (sleep-ms 5) 0)
(check "echo" (slow-echo "x" 1) "x!")
(check "float" (slow-float 1) 1.5)
(check "sum" (offload-sum 1000) 500500)
(define rfd (pipe-open))
(check "timeout" (wait-read rfd 20) -2)
(pipe-poke)
(check "ready" (>= (wait-read rfd 1000) 0) #t)
(display "DONE\\n")
"""
        bench_body = """
(check "sum-fiber" (fiber:join (fiber:spawn (lambda () (offload-sum 1000)))) 500500)
(check "sum-top" (offload-sum 10) 55)
(display "DONE\\n")
"""
        with tempfile.TemporaryDirectory() as td:
            self._ok(_run(Path(td), body, bench=False))
        with tempfile.TemporaryDirectory() as td:
            self._ok(_run(Path(td), bench_body))

    def test_blocking_handle_roots(self) -> None:
        # Scheduler workers resolve pending BLOCKING handles while sibling
        # fibers allocate and reclaim; a resolved handle must be rooted before
        # the caller stores it, or GC finalizes the native object under it.
        body = """
(define hs-fibers
  (map (lambda (i) (fiber:spawn (lambda () (slow-handle (+ 10 (modulo i 20))))))
       (iota 32)))
(define (churn-worker id)
  (let loop ((i 0) (acc (list)))
    (if (< i 40000)
        (begin
          (string-append "pad-" (number->string id) "-" (number->string i))
          (vector id i (list id (number->string i)))
          (loop (+ i 1) (if (= (modulo i 64) 0) (list) (cons i acc))))
        #t)))
(define cs (map (lambda (i) (fiber:spawn (lambda () (churn-worker i)))) (iota 4)))
(define hs (map fiber:join hs-fibers))
(for-each fiber:join cs)
(check "handle-count" (length hs) 32)
(check "handles-still-live" (finalized) 0)
(display "DONE\\n")
"""
        with tempfile.TemporaryDirectory() as td:
            proc = _run(Path(td), body, workers=4)
            self._ok(proc)

    def test_fiber_aware_cross_worker_host_binding(self) -> None:
        # Issue #6164: an AURA_EXT_FIBER_AWARE extension that parks in wait_fd
        # and resumes on a different worker OS thread must retain its host
        # binding so make_vector / make_list / make_bytes / make_string succeed.
        ext_src = r"""
#define _GNU_SOURCE
#include "aura_ext.h"
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <unistd.h>

const uint32_t aura_ext_abi = AURA_EXT_ABI;
const uint32_t aura_ext_value_abi = AURA_VALUE_ABI;
static const aura_host_api* g_host = NULL;

struct poke_arg {
    int wfd;
    int delay_ms;
};

static void* poke_thread(void* p) {
    struct poke_arg* a = (struct poke_arg*)p;
    usleep((useconds_t)a->delay_ms * 1000u);
    char b = 'x';
    ssize_t n = write(a->wfd, &b, 1);
    (void)n;
    close(a->wfd);
    free(a);
    return NULL;
}

static long current_tid(void) {
    return (long)syscall(SYS_gettid);
}

static aura_v fn_wait_and_build(const aura_v* args, size_t nargs) {
    int64_t tag = 0;
    if (nargs < 1 || g_host->as_int(args[0], &tag) != 0)
        return g_host->make_error("bad tag");
    int fds[2] = {-1, -1};
    if (pipe(fds) != 0)
        return g_host->make_error("pipe failed");
    fcntl(fds[0], F_SETFL, O_NONBLOCK);
    fcntl(fds[1], F_SETFL, O_NONBLOCK);

    struct poke_arg* pa = (struct poke_arg*)malloc(sizeof(*pa));
    if (!pa) {
        close(fds[0]);
        close(fds[1]);
        return g_host->make_error("oom");
    }
    pa->wfd = fds[1];
    pa->delay_ms = 15 + (int)((15 - (tag % 16)) * 3);
    pthread_t th;
    if (pthread_create(&th, NULL, poke_thread, pa) != 0) {
        free(pa);
        close(fds[0]);
        close(fds[1]);
        return g_host->make_error("pthread_create failed");
    }
    pthread_detach(th);

    long before = current_tid();
    int rc = g_host->wait_fd(fds[0], AURA_EXT_FD_READ, 5000);
    if (rc != AURA_EXT_OK) {
        close(fds[0]);
        return g_host->make_error("wait_fd failed");
    }
    char buf[8];
    ssize_t n = read(fds[0], buf, sizeof(buf));
    (void)n;
    close(fds[0]);
    long after = current_tid();
    int migrated = (before != after) ? 1 : 0;

    aura_v s = g_host->make_string("ok", 2);
    const uint8_t raw[3] = {0x41, 0x42, (uint8_t)(tag & 0xff)};
    aura_v b = g_host->make_bytes(raw, 3);
    aura_v litems[2] = {g_host->make_int(tag), s};
    aura_v lst = g_host->make_list(litems, 2);
    aura_v vitems[4] = {g_host->make_int(migrated), s, b, lst};
    return g_host->make_vector(vitems, 4);
}

int aura_ext_init(const aura_host_api* host, void (*reg)(const aura_prim_desc*)) {
    g_host = host;
    static const aura_prim_desc prims[] = {
        {"wait_and_build", "(i64) -> any", 0, AURA_EXT_FIBER_AWARE, fn_wait_and_build},
    };
    reg(&prims[0]);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            c_path = work / "cross6164.c"
            so_path = work / "cross6164.so"
            c_path.write_text(ext_src)
            built = subprocess.run(
                [
                    "gcc",
                    "-shared",
                    "-fPIC",
                    "-O2",
                    "-pthread",
                    "-I",
                    str(ROOT / "include"),
                    str(c_path),
                    "-o",
                    str(so_path),
                ],
                capture_output=True,
                text=True,
                timeout=wait_utils.scaled_timeout(60),
            )
            self.assertEqual(built.returncode, 0, built.stderr)

            body = f"""
(require "std/ffi" all:)
(require "std/bytes" all:)
(define img (ext:load "{so_path}" "cross6164"))
(define wait-and-build (ext:func img "wait_and_build"))
(define (check label got expected)
  (if (equal? got expected)
      #t
      (begin
        (display (string-append "FAIL " label ": got=" (format "~a" got)
                                " expected=" (format "~a" expected) "\n"))
        (error (string-append "check failed: " label)))))
(define (run-one idx)
  (let ((res (wait-and-build idx)))
    (check "is-vec" (vector? res) #t)
    (check "vec-len" (vector-length res) 4)
    (check "str" (vector-ref res 1) "ok")
    (check "bytes-len" (bytes-length (vector-ref res 2)) 3)
    (check "bytes-b2" (bytes-ref (vector-ref res 2) 2) (modulo idx 256))
    (check "list" (vector-ref res 3) (list idx "ok"))
    (vector-ref res 0)))
(define fs (map (lambda (i) (fiber:spawn (lambda () (run-one i)))) (iota 24)))
(define migrated-count 0)
(for-each (lambda (f) (set! migrated-count (+ migrated-count (fiber:join f)))) fs)
(display (string-append "VAL migrated=" (number->string migrated-count) "\n"))
(display "DONE\n")
"""
            script = work / "case6164.aura"
            script.write_text(body)
            env = dict(os.environ)
            env.pop("AURA_PKG_INDEX", None)
            env.pop("AURA_SANDBOX", None)
            env["AURA_PIPELINE_STRICT"] = "0"
            proc = subprocess.run(
                [
                    str(AURA_BIN),
                    "--worker-threads=4",
                    "--quiet",
                    "--preset",
                    "prod",
                    "--grant",
                    "ffi",
                    "--fiber-backend=scheduler",
                    str(script),
                ],
                cwd=work,
                env=env,
                capture_output=True,
                text=True,
                timeout=wait_utils.scaled_timeout(60),
            )
            self._ok(proc)
            vals = _values(proc.stdout)
            migrated = int(vals.get("migrated", "0"))
            print(f"cross6164_migrated={migrated}")
            self.assertGreater(migrated, 0, f"expected cross-worker migrations, got {proc.stdout}")

    def test_multiple_string_views_no_overwrite(self) -> None:
        """Issue #6165: simultaneous string_data/bytes_view calls must not overwrite earlier views."""
        ext_src = r"""
#include "aura_ext.h"
#include <stdint.h>
#include <string.h>

const uint32_t aura_ext_abi = AURA_EXT_ABI;
const uint32_t aura_ext_value_abi = AURA_VALUE_ABI;
static const aura_host_api* g_host = NULL;

static aura_v fn_check_views(const aura_v* args, size_t nargs) {
    if (nargs < 2)
        return g_host->make_error("need 2 string args");

    /* 1. Two bytes_view calls (exact pg_tcp_exec_sbuf pattern: name + SQL). */
    aura_bytes_view v1 = {0}, v2 = {0};
    if (g_host->bytes_view(args[0], &v1) != 0 || g_host->bytes_view(args[1], &v2) != 0)
        return g_host->make_error("bytes_view failed");
    if (v1.data == NULL || v2.data == NULL || v1.data == v2.data)
        return g_host->make_error("bytes_view aliased pointer");

    /* 2. Two string_data calls (verify NUL termination & distinct pointers). */
    const char* s1 = NULL;
    const char* s2 = NULL;
    size_t l1 = 0, l2 = 0;
    if (g_host->string_data(args[0], &s1, &l1) != 0 ||
        g_host->string_data(args[1], &s2, &l2) != 0)
        return g_host->make_error("string_data failed");
    if (s1 == NULL || s2 == NULL || s1 == s2)
        return g_host->make_error("string_data aliased pointer");
    if (s1[l1] != '\0' || s2[l2] != '\0')
        return g_host->make_error("string_data not NUL-terminated");
    if (l1 != v1.len || l2 != v2.len ||
        memcmp(v1.data, s1, l1) != 0 || memcmp(v2.data, s2, l2) != 0)
        return g_host->make_error("bytes_view vs string_data mismatch");

    /* 3. Two newly minted strings in the same call. */
    aura_v m1 = g_host->make_string("mint_alpha", 10);
    const char* ms1 = NULL;
    size_t ml1 = 0;
    if (g_host->string_data(m1, &ms1, &ml1) != 0)
        return g_host->make_error("string_data m1 failed");
    aura_v m2 = g_host->make_string("mint_beta_longer_than_30_bytes_for_long_slot", 44);
    const char* ms2 = NULL;
    size_t ml2 = 0;
    if (g_host->string_data(m2, &ms2, &ml2) != 0)
        return g_host->make_error("string_data m2 failed");
    if (ms1 == ms2 || ml1 != 10 || memcmp(ms1, "mint_alpha", 10) != 0 ||
        ml2 != 44 || memcmp(ms2, "mint_beta_longer_than_30_bytes_for_long_slot", 44) != 0)
        return g_host->make_error("minted views overwritten");

    /* Build result string from v1 (taken BEFORE v2) + "|" + v2 to prove v1 survived. */
    char out[256];
    if (v1.len + 1 + v2.len >= sizeof(out))
        return g_host->make_error("too long");
    memcpy(out, v1.data, v1.len);
    out[v1.len] = '|';
    memcpy(out + v1.len + 1, v2.data, v2.len);
    return g_host->make_string(out, v1.len + 1 + v2.len);
}

int aura_ext_init(const aura_host_api* host, void (*reg)(const aura_prim_desc*)) {
    g_host = host;
    static const aura_prim_desc prims[] = {
        {"check_views", "(str, str) -> str", 0, 0, fn_check_views},
        {"check_views_blocking", "(str, str) -> str", 0, AURA_EXT_BLOCKING, fn_check_views},
    };
    reg(&prims[0]);
    reg(&prims[1]);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            c_path = work / "views6165.c"
            so_path = work / "views6165.so"
            c_path.write_text(ext_src)
            built = subprocess.run(
                [
                    "gcc",
                    "-shared",
                    "-fPIC",
                    "-O2",
                    "-I",
                    str(ROOT / "include"),
                    str(c_path),
                    "-o",
                    str(so_path),
                ],
                capture_output=True,
                text=True,
                timeout=wait_utils.scaled_timeout(60),
            )
            self.assertEqual(built.returncode, 0, built.stderr)

            stmt = "aura_pg_stmt_3"
            sql = "INSERT INTO alerts (id, body) VALUES ($1, $2)"
            expected = f"{stmt}|{sql}"
            body = f"""
(require "std/ffi" all:)
(define img (ext:load "{so_path}" "views6165"))
(define check-views (ext:func img "check_views"))
(define check-views-blocking (ext:func img "check_views_blocking"))
(define s1 "{stmt}")
(define s2 "{sql}")
(define r1 (check-views s1 s2))
(define r2 (check-views-blocking s1 s2))
(display (string-append "VAL r1=" r1 "\n"))
(display (string-append "VAL r2=" r2 "\n"))
(display "DONE\n")
"""
            script = work / "case6165.aura"
            script.write_text(body)
            env = dict(os.environ)
            env.pop("AURA_PKG_INDEX", None)
            env.pop("AURA_SANDBOX", None)
            env["AURA_PIPELINE_STRICT"] = "0"
            for extra_args in ([], ["--jit"]):
                proc = subprocess.run(
                    [
                        str(AURA_BIN),
                        "--quiet",
                        "--preset",
                        "prod",
                        "--grant",
                        "ffi",
                        *extra_args,
                        str(script),
                    ],
                    cwd=work,
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=wait_utils.scaled_timeout(60),
                )
                self._ok(proc)
                vals = _values(proc.stdout)
                self.assertEqual(vals.get("r1"), expected, f"mode={extra_args} out={proc.stdout}")
                self.assertEqual(vals.get("r2"), expected, f"mode={extra_args} out={proc.stdout}")


if __name__ == "__main__":
    unittest.main()
