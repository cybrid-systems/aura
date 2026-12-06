/* Example aura_ext ABI 1 library: adler32, a fixnum identity, and the
 * thread contract of #5702:
 *   sleep_ms, slow_echo, slow_float, slow_handle  BLOCKING (run on the
 *     host's offload pool when called from a scheduler fiber)
 *   pipe_open, pipe_poke, wait_read                FIBER_AWARE wait_fd
 *   offload_sum                                    host offload()
 *   finalized                                      handles finalized so far
 *   bytes_copy, bytes_wrap, bytes_len, released    first-class bytes (#5842)
 *   rows, slow_rows, rows_ns                       vector / list of rows (#5841)
 *   list_rows, slow_list_rows                      make_rows: list of row lists (#5856)
 *   typed_rows, slow_typed_rows                    make_rows_typed: typed cells (#5856)
 *   f64_make, f32_make, f64_sum, f32_sum           f64/f32 vectors as bytes
 *   slow_f64                                       BLOCKING f64 vector
 *
 *   gcc -shared -fPIC -O2 -I include examples/aura-ext/demo.c -o demo.so
 */
#define _POSIX_C_SOURCE 200809L

#include "aura_ext.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

const uint32_t aura_ext_abi = AURA_EXT_ABI;
const uint32_t aura_ext_value_abi = AURA_VALUE_ABI;

static const aura_host_api* g_host;

static aura_v demo_adler32(const aura_v* args, size_t nargs) {
    const char* data = 0;
    size_t len = 0;
    size_t index;
    unsigned a = 1;
    unsigned b = 0;
    if (g_host == 0 || g_host->string_data == 0 || g_host->make_int == 0 || g_host->make_error == 0)
        return 0;
    if (nargs != 1 || g_host->string_data(args[0], &data, &len) != 0 || data == 0)
        return g_host->make_error("adler32: expected a string");
    for (index = 0; index < len; ++index) {
        a = (a + (unsigned char)data[index]) % 65521u;
        b = (b + a) % 65521u;
    }
    return g_host->make_int((int64_t)((b << 16) | a));
}

static aura_v demo_id(const aura_v* args, size_t nargs) {
    if (nargs != 1) {
        if (g_host != 0 && g_host->make_error != 0)
            return g_host->make_error("id: expected one value");
        return 0;
    }
    return args[0];
}

static aura_v demo_sleep_ms(const aura_v* args, size_t nargs) {
    int64_t ms = 0;
    struct timespec delay;
    if (g_host == 0 || g_host->as_int == 0 || g_host->make_int == 0 || g_host->make_error == 0)
        return 0;
    if (nargs != 1 || g_host->as_int(args[0], &ms) != 0 || ms < 0)
        return g_host->make_error("sleep_ms: expected a non-negative int");
    delay.tv_sec = (time_t)(ms / 1000);
    delay.tv_nsec = (long)((ms % 1000) * 1000000L);
    nanosleep(&delay, 0);
    return g_host->make_int(0);
}

static void sleep_for(int64_t ms) {
    struct timespec delay;
    delay.tv_sec = (time_t)(ms / 1000);
    delay.tv_nsec = (long)((ms % 1000) * 1000000L);
    nanosleep(&delay, 0);
}

static int64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

/* (slow_echo text ms): sleeps, then returns text with "!" appended. */
static aura_v demo_slow_echo(const aura_v* args, size_t nargs) {
    const char* data = 0;
    size_t len = 0;
    int64_t ms = 0;
    char buf[256];
    if (nargs != 2 || g_host->string_data(args[0], &data, &len) != 0 ||
        g_host->as_int(args[1], &ms) != 0 || len + 1 >= sizeof buf)
        return g_host->make_error("slow_echo: expected a short string and ms");
    memcpy(buf, data, len);
    sleep_for(ms);
    buf[len] = '!';
    return g_host->make_string(buf, len + 1);
}

/* (slow_float ms): sleeps, then returns 1.5. */
static aura_v demo_slow_float(const aura_v* args, size_t nargs) {
    int64_t ms = 0;
    if (nargs != 1 || g_host->as_int(args[0], &ms) != 0)
        return g_host->make_error("slow_float: expected ms");
    sleep_for(ms);
    return g_host->make_float(1.5);
}

static atomic_long g_finalized;

static void count_finalize(void* ptr) {
    free(ptr);
    atomic_fetch_add(&g_finalized, 1);
}

/* (slow_handle ms): sleeps, then returns a handle whose finalizer counts. */
static aura_v demo_slow_handle(const aura_v* args, size_t nargs) {
    int64_t ms = 0;
    void* box;
    if (nargs != 1 || g_host->as_int(args[0], &ms) != 0)
        return g_host->make_error("slow_handle: expected ms");
    sleep_for(ms);
    box = malloc(16);
    if (box == 0)
        return g_host->make_error("slow_handle: out of memory");
    return g_host->make_handle(box, count_finalize);
}

static aura_v demo_finalized(const aura_v* args, size_t nargs) {
    (void)args;
    (void)nargs;
    return g_host->make_int((int64_t)atomic_load(&g_finalized));
}

/* (bytes_copy s): a copy of string s as Aura bytes. */
static aura_v demo_bytes_copy(const aura_v* args, size_t nargs) {
    const char* data = 0;
    size_t len = 0;
    if (nargs != 1 || g_host->string_data(args[0], &data, &len) != 0)
        return g_host->make_error("bytes_copy: expected a string");
    return g_host->make_bytes((const uint8_t*)data, len);
}

static atomic_long g_released;

static void count_release(void* cookie) {
    free(cookie);
    atomic_fetch_add(&g_released, 1);
}

/* (bytes_wrap n): n bytes 0..n-1 in a malloc buffer Aura reads in place;
 * the buffer is freed by release(cookie). Needs make_external_bytes. */
static aura_v demo_bytes_wrap(const aura_v* args, size_t nargs) {
    int64_t n = 0;
    uint8_t* buf;
    int64_t i;
    if (g_host->size < offsetof(aura_host_api, make_external_bytes) + sizeof(void*) ||
        g_host->make_external_bytes == 0)
        return g_host->make_error("bytes_wrap: host has no make_external_bytes");
    if (nargs != 1 || g_host->as_int(args[0], &n) != 0 || n < 1 || n > 4096)
        return g_host->make_error("bytes_wrap: expected 1..4096");
    buf = (uint8_t*)malloc((size_t)n);
    if (buf == 0)
        return g_host->make_error("bytes_wrap: out of memory");
    for (i = 0; i < n; ++i)
        buf[i] = (uint8_t)i;
    return g_host->make_external_bytes(buf, (size_t)n, count_release, buf);
}

/* (bytes_len b): bytes_view length, or -1 when b is not bytes/string. */
static aura_v demo_bytes_len(const aura_v* args, size_t nargs) {
    aura_bytes_view view;
    if (nargs != 1 || g_host->bytes_view(args[0], &view) != 0)
        return g_host->make_int(-1);
    return g_host->make_int((int64_t)view.len);
}

/* (f64_make n) / (f32_make n): elements i * 0.5 for i in [0, n). */
static aura_v demo_f64_make(const aura_v* args, size_t nargs) {
    double xs[64];
    int64_t n = 0;
    int64_t i;
    if (nargs != 1 || g_host->as_int(args[0], &n) != 0 || n < 0 || n > 64)
        return g_host->make_error("f64_make: expected 0..64");
    for (i = 0; i < n; ++i)
        xs[i] = (double)i * 0.5;
    return g_host->make_f64_vector(xs, (size_t)n);
}

static aura_v demo_f32_make(const aura_v* args, size_t nargs) {
    float xs[64];
    int64_t n = 0;
    int64_t i;
    if (nargs != 1 || g_host->as_int(args[0], &n) != 0 || n < 0 || n > 64)
        return g_host->make_error("f32_make: expected 0..64");
    for (i = 0; i < n; ++i)
        xs[i] = (float)i * 0.5f;
    return g_host->make_f32_vector(xs, (size_t)n);
}

/* (f64_sum v) / (f32_sum v): 2 * sum of the view, or -1 when refused. */
static aura_v demo_f64_sum(const aura_v* args, size_t nargs) {
    aura_f64_view view;
    double sum = 0.0;
    size_t i;
    if (nargs != 1 || g_host->f64_view(args[0], &view) != 0)
        return g_host->make_int(-1);
    for (i = 0; i < view.len; ++i)
        sum += view.data[i];
    return g_host->make_int((int64_t)(sum * 2.0));
}

static aura_v demo_f32_sum(const aura_v* args, size_t nargs) {
    aura_f32_view view;
    double sum = 0.0;
    size_t i;
    if (nargs != 1 || g_host->f32_view(args[0], &view) != 0)
        return g_host->make_int(-1);
    for (i = 0; i < view.len; ++i)
        sum += (double)view.data[i];
    return g_host->make_int((int64_t)(sum * 2.0));
}

/* (slow_f64 ms): BLOCKING; three elements 0.5 1.5 2.5 after ms. */
static aura_v demo_slow_f64(const aura_v* args, size_t nargs) {
    const double xs[3] = {0.5, 1.5, 2.5};
    int64_t ms = 0;
    if (nargs != 1 || g_host->as_int(args[0], &ms) != 0)
        return g_host->make_error("slow_f64: expected ms");
    sleep_for(ms);
    return g_host->make_f64_vector(xs, 3);
}

static aura_v demo_released(const aura_v* args, size_t nargs) {
    (void)args;
    (void)nargs;
    return g_host->make_int((int64_t)atomic_load(&g_released));
}

static _Atomic int64_t g_rows_ns;

static int64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static int has_containers(void) {
    return g_host->size >= offsetof(aura_host_api, make_list) + sizeof(void*) &&
           g_host->make_vector != 0 && g_host->make_list != 0;
}

/* A list of n rows; row i is the 8-element vector
 *   #(i  i+0.5  "r<i>"  bytes "b<i>"  (i i+1)  #t  void  -i)
 * built in a stack array and handed over with one make_vector. */
static aura_v build_rows(int64_t n) {
    aura_v* rows;
    aura_v out;
    int64_t i;
    int64_t t0 = now_ns();
    rows = (aura_v*)malloc((size_t)(n > 0 ? n : 1) * sizeof *rows);
    if (rows == 0)
        return g_host->make_error("rows: out of memory");
    for (i = 0; i < n; ++i) {
        char text[32];
        aura_v cells[8];
        aura_v pair[2];
        int len = snprintf(text, sizeof text, "r%lld", (long long)i);
        cells[0] = g_host->make_int(i);
        cells[1] = g_host->make_float((double)i + 0.5);
        cells[2] = g_host->make_string(text, (size_t)len);
        text[0] = 'b';
        cells[3] = g_host->make_bytes((const uint8_t*)text, (size_t)len);
        pair[0] = g_host->make_int(i);
        pair[1] = g_host->make_int(i + 1);
        cells[4] = g_host->make_list(pair, 2);
        cells[5] = AURA_V_TRUE;
        cells[6] = AURA_V_VOID;
        cells[7] = g_host->make_int(-i);
        rows[i] = g_host->make_vector(cells, 8);
    }
    out = g_host->make_list(rows, (size_t)n);
    free(rows);
    atomic_store(&g_rows_ns, now_ns() - t0);
    return out;
}

/* (rows n): see build_rows. */
static aura_v demo_rows(const aura_v* args, size_t nargs) {
    int64_t n = 0;
    if (!has_containers())
        return g_host->make_error("rows: host has no make_vector / make_list");
    if (nargs != 1 || g_host->as_int(args[0], &n) != 0 || n < 0 || n > 1000000)
        return g_host->make_error("rows: expected 0..1000000");
    return build_rows(n);
}

/* (slow_rows n ms): BLOCKING; sleeps, then builds the same rows. */
static aura_v demo_slow_rows(const aura_v* args, size_t nargs) {
    int64_t n = 0;
    int64_t ms = 0;
    if (!has_containers())
        return g_host->make_error("slow_rows: host has no make_vector / make_list");
    if (nargs != 2 || g_host->as_int(args[0], &n) != 0 || g_host->as_int(args[1], &ms) != 0 ||
        n < 0 || n > 100000)
        return g_host->make_error("slow_rows: expected n ms");
    sleep_for(ms);
    return build_rows(n);
}

static int has_make_rows(void) {
    return g_host->size >= offsetof(aura_host_api, make_rows) + sizeof(void*) &&
           g_host->make_rows != 0;
}

/* A list of n rows built with one make_rows call; row i is the list
 *   (i  "r<i>"  i+0.5  bytes "b<i>") */
static aura_v build_list_rows(int64_t n) {
    aura_v* cells;
    aura_v out;
    int64_t i;
    cells = (aura_v*)malloc((size_t)(n > 0 ? n : 1) * 4 * sizeof *cells);
    if (cells == 0)
        return g_host->make_error("list_rows: out of memory");
    for (i = 0; i < n; ++i) {
        char text[32];
        int len = snprintf(text, sizeof text, "r%lld", (long long)i);
        cells[4 * i] = g_host->make_int(i);
        cells[4 * i + 1] = g_host->make_string(text, (size_t)len);
        cells[4 * i + 2] = g_host->make_float((double)i + 0.5);
        text[0] = 'b';
        cells[4 * i + 3] = g_host->make_bytes((const uint8_t*)text, (size_t)len);
    }
    out = g_host->make_rows(cells, (size_t)n, 4);
    free(cells);
    return out;
}

/* (list_rows n): see build_list_rows. */
static aura_v demo_list_rows(const aura_v* args, size_t nargs) {
    int64_t n = 0;
    if (!has_make_rows())
        return g_host->make_error("list_rows: host has no make_rows");
    if (nargs != 1 || g_host->as_int(args[0], &n) != 0 || n < 0 || n > 1000000)
        return g_host->make_error("list_rows: expected 0..1000000");
    return build_list_rows(n);
}

/* (slow_list_rows n ms): BLOCKING; sleeps, then builds the same rows. */
static aura_v demo_slow_list_rows(const aura_v* args, size_t nargs) {
    int64_t n = 0;
    int64_t ms = 0;
    if (!has_make_rows())
        return g_host->make_error("slow_list_rows: host has no make_rows");
    if (nargs != 2 || g_host->as_int(args[0], &n) != 0 || g_host->as_int(args[1], &ms) != 0 ||
        n < 0 || n > 100000)
        return g_host->make_error("slow_list_rows: expected n ms");
    sleep_for(ms);
    return build_list_rows(n);
}

#ifdef AURA_EXT_HAS_MAKE_ROWS_TYPED
static int has_make_rows_typed(void) {
    return g_host->size >= offsetof(aura_host_api, make_rows_typed) + sizeof(void*) &&
           g_host->make_rows_typed != 0;
}

/* A list of n rows from one make_rows_typed call; row i is the list
 *   (i  "r<i>"  i+0.5  bytes "b<i>"  #(i i+0.25)  #t)
 * The text lives in one buffer and the floats in another, as a decoder
 * would hold them; the host copies both during the call. */
static aura_v build_typed_rows(int64_t n) {
    enum { NC = 6 };
    size_t count = (size_t)(n > 0 ? n : 1);
    aura_cell* cells = (aura_cell*)malloc(count * NC * sizeof *cells);
    char* text = (char*)malloc(count * 2 * 24);
    double* nums = (double*)malloc(count * 2 * sizeof *nums);
    aura_v out;
    int64_t i;
    if (cells == 0 || text == 0 || nums == 0) {
        free(cells);
        free(text);
        free(nums);
        return g_host->make_error("typed_rows: out of memory");
    }
    for (i = 0; i < n; ++i) {
        aura_cell* row = cells + NC * i;
        char* r = text + 48 * i;
        char* b = r + 24;
        int len = snprintf(r, 24, "r%lld", (long long)i);
        (void)snprintf(b, 24, "b%lld", (long long)i);
        nums[2 * i] = (double)i;
        nums[2 * i + 1] = (double)i + 0.25;
        row[0].kind = AURA_CELL_INT;
        row[0].len = 0;
        row[0].u.i = i;
        row[1].kind = AURA_CELL_STRING;
        row[1].len = (uint32_t)len;
        row[1].u.p = r;
        row[2].kind = AURA_CELL_FLOAT;
        row[2].len = 0;
        row[2].u.f = (double)i + 0.5;
        row[3].kind = AURA_CELL_BYTES;
        row[3].len = (uint32_t)len;
        row[3].u.p = b;
        row[4].kind = AURA_CELL_FLOATS;
        row[4].len = 2;
        row[4].u.p = nums + 2 * i;
        row[5].kind = AURA_CELL_VALUE;
        row[5].len = 0;
        row[5].u.v = AURA_V_TRUE;
    }
    out = g_host->make_rows_typed(cells, (size_t)n, NC);
    free(cells);
    free(text);
    free(nums);
    return out;
}

/* (typed_rows n): see build_typed_rows. */
static aura_v demo_typed_rows(const aura_v* args, size_t nargs) {
    int64_t n = 0;
    if (!has_make_rows_typed())
        return g_host->make_error("typed_rows: host has no make_rows_typed");
    if (nargs != 1 || g_host->as_int(args[0], &n) != 0 || n < 0 || n > 1000000)
        return g_host->make_error("typed_rows: expected 0..1000000");
    return build_typed_rows(n);
}

/* (slow_typed_rows n ms): BLOCKING; sleeps, then builds the same rows. */
static aura_v demo_slow_typed_rows(const aura_v* args, size_t nargs) {
    int64_t n = 0;
    int64_t ms = 0;
    if (!has_make_rows_typed())
        return g_host->make_error("slow_typed_rows: host has no make_rows_typed");
    if (nargs != 2 || g_host->as_int(args[0], &n) != 0 || g_host->as_int(args[1], &ms) != 0 ||
        n < 0 || n > 100000)
        return g_host->make_error("slow_typed_rows: expected n ms");
    sleep_for(ms);
    return build_typed_rows(n);
}
#endif

/* (rows_ns): nanoseconds the last rows / slow_rows call spent building. */
static aura_v demo_rows_ns(const aura_v* args, size_t nargs) {
    (void)args;
    (void)nargs;
    return g_host->make_int((int64_t)atomic_load(&g_rows_ns));
}

static int g_pipe[2] = {-1, -1};
static _Atomic int64_t g_poked_us;

/* (pipe_open): opens the demo pipe; returns its read fd. */
static aura_v demo_pipe_open(const aura_v* args, size_t nargs) {
    (void)args;
    (void)nargs;
    if (g_pipe[0] < 0 && pipe(g_pipe) != 0)
        return g_host->make_error("pipe_open: pipe failed");
    return g_host->make_int(g_pipe[0]);
}

/* (pipe_poke): writes one byte and records when. */
static aura_v demo_pipe_poke(const aura_v* args, size_t nargs) {
    char byte = 'x';
    (void)args;
    (void)nargs;
    atomic_store(&g_poked_us, now_us());
    if (g_pipe[1] < 0 || write(g_pipe[1], &byte, 1) != 1)
        return g_host->make_error("pipe_poke: write failed");
    return g_host->make_int(0);
}

/* (wait_read fd timeout-ms): microseconds from the poke to the wake-up,
 * -2 on timeout, -3 on cancel, -1 on error. Reads the byte. */
static aura_v demo_wait_read(const aura_v* args, size_t nargs) {
    int64_t fd = 0;
    int64_t timeout = 0;
    int rc;
    char byte;
    if (nargs != 2 || g_host->as_int(args[0], &fd) != 0 || g_host->as_int(args[1], &timeout) != 0)
        return g_host->make_error("wait_read: expected fd and timeout");
    rc = g_host->wait_fd((int)fd, AURA_EXT_FD_READ, timeout);
    if (rc == AURA_EXT_ETIMEDOUT)
        return g_host->make_int(-2);
    if (rc == AURA_EXT_ECANCELED)
        return g_host->make_int(-3);
    if (rc != AURA_EXT_OK)
        return g_host->make_int(-1);
    {
        const int64_t woke = now_us() - atomic_load(&g_poked_us);
        if (read((int)fd, &byte, 1) != 1)
            return g_host->make_int(-1);
        return g_host->make_int(woke);
    }
}

typedef struct SumJob {
    int64_t n;
    int64_t sum;
} SumJob;

static void sum_job(void* arg) {
    SumJob* job = (SumJob*)arg;
    int64_t i;
    job->sum = 0;
    for (i = 1; i <= job->n; ++i)
        job->sum += i;
}

/* (offload_sum n): 1 + ... + n computed through host offload(). */
static aura_v demo_offload_sum(const aura_v* args, size_t nargs) {
    SumJob job;
    if (nargs != 1 || g_host->as_int(args[0], &job.n) != 0)
        return g_host->make_error("offload_sum: expected n");
    if (g_host->offload(sum_job, &job) != AURA_EXT_OK)
        return g_host->make_error("offload_sum: offload failed");
    return g_host->make_int(job.sum);
}

static void publish(void (*reg)(const aura_prim_desc*), const char* name, const char* sig,
                    uint32_t flags, aura_v (*fn)(const aura_v*, size_t)) {
    aura_prim_desc desc;
    desc.name = name;
    desc.sig = sig;
    desc.effects = 0;
    desc.flags = flags;
    desc.fn = fn;
    reg(&desc);
}

int aura_ext_init(const aura_host_api* host, void (*reg)(const aura_prim_desc*)) {
    if (host == 0 || reg == 0)
        return 1;
    g_host = host;
    publish(reg, "adler32", "(String) -> Int", AURA_EXT_PURE, demo_adler32);
    publish(reg, "id", "(Int) -> Int", AURA_EXT_PURE | AURA_EXT_NO_ALLOC, demo_id);
    publish(reg, "sleep_ms", "(Int) -> Int", AURA_EXT_BLOCKING, demo_sleep_ms);
    publish(reg, "slow_echo", "(String Int) -> String", AURA_EXT_BLOCKING, demo_slow_echo);
    publish(reg, "slow_float", "(Int) -> Float", AURA_EXT_BLOCKING, demo_slow_float);
    publish(reg, "slow_handle", "(Int) -> Handle", AURA_EXT_BLOCKING, demo_slow_handle);
    publish(reg, "finalized", "() -> Int", 0, demo_finalized);
    publish(reg, "pipe_open", "() -> Int", 0, demo_pipe_open);
    publish(reg, "pipe_poke", "() -> Int", 0, demo_pipe_poke);
    publish(reg, "wait_read", "(Int Int) -> Int", AURA_EXT_FIBER_AWARE, demo_wait_read);
    publish(reg, "offload_sum", "(Int) -> Int", 0, demo_offload_sum);
    publish(reg, "bytes_copy", "(String) -> Bytes", 0, demo_bytes_copy);
    publish(reg, "bytes_wrap", "(Int) -> Bytes", 0, demo_bytes_wrap);
    publish(reg, "bytes_len", "(Any) -> Int", 0, demo_bytes_len);
    publish(reg, "released", "() -> Int", 0, demo_released);
    publish(reg, "rows", "(Int) -> List", 0, demo_rows);
    publish(reg, "slow_rows", "(Int Int) -> List", AURA_EXT_BLOCKING, demo_slow_rows);
    publish(reg, "list_rows", "(Int) -> List", 0, demo_list_rows);
    publish(reg, "slow_list_rows", "(Int Int) -> List", AURA_EXT_BLOCKING, demo_slow_list_rows);
#ifdef AURA_EXT_HAS_MAKE_ROWS_TYPED
    publish(reg, "typed_rows", "(Int) -> List", 0, demo_typed_rows);
    publish(reg, "slow_typed_rows", "(Int Int) -> List", AURA_EXT_BLOCKING, demo_slow_typed_rows);
#endif
    publish(reg, "rows_ns", "() -> Int", 0, demo_rows_ns);
    publish(reg, "f64_make", "(Int) -> Bytes", 0, demo_f64_make);
    publish(reg, "f32_make", "(Int) -> Bytes", 0, demo_f32_make);
    publish(reg, "f64_sum", "(Any) -> Int", 0, demo_f64_sum);
    publish(reg, "f32_sum", "(Any) -> Int", 0, demo_f32_sum);
    publish(reg, "slow_f64", "(Int) -> Bytes", AURA_EXT_BLOCKING, demo_slow_f64);
    return 0;
}
