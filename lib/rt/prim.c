/* Pure primitives for the --emit-c image (#5557, batches B1–B5).
 * The image owns strings, symbols, errors, and closure calls. */
#define _POSIX_C_SOURCE 200809L

#include "aura_rt.h"

#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum { PRIM_CAP = 64, F64_CAP = 19, IMM_CAP = 256, IMM_TY = 12u };

static AuraRtPrimHost g_host;
static int64_t g_imm[IMM_CAP];
static uint32_t g_imm_n;
static uint64_t g_gs;

void aura_rt_prim_set_host(const AuraRtPrimHost* host) {
    if (host != 0)
        g_host = *host;
    else
        memset(&g_host, 0, sizeof g_host);
}

void aura_rt_prim_reset(void) {
    memset(&g_host, 0, sizeof g_host);
    memset(g_imm, 0, sizeof g_imm);
    g_imm_n = 0;
    g_gs = 0;
}

void aura_rt_prim_trace(void (*fn)(int64_t* slot, void* ctx), void* ctx) {
    uint32_t i;
    if (fn == 0)
        return;
    for (i = 0; i < g_imm_n; ++i)
        fn(&g_imm[i], ctx);
}

static int64_t p_void(void) {
    return AURA_V_VOID;
}

static int64_t p_bool(int v) {
    return v ? AURA_V_TRUE : AURA_V_FALSE;
}

static int64_t p_err(const char* msg) {
    if (g_host.type_error != 0)
        return g_host.type_error(msg != 0 ? msg : "type error");
    return p_void();
}

static int64_t p_bare(void) {
    if (g_host.bare_error != 0)
        return g_host.bare_error();
    return p_void();
}

static int p_is_err(int64_t v) {
    return g_host.is_error != 0 && g_host.is_error(v);
}

static int p_is_int(int64_t v) {
    return AURA_IS_FIXNUM(v);
}

static int64_t p_unbox(int64_t v) {
    return aura_rt_unbox_fixnum(v);
}

static int64_t p_box(int64_t n) {
    if (n > AURA_FIXNUM_MAX || n < AURA_FIXNUM_MIN)
        return aura_rt_box_f64((double)n);
    return (int64_t)((uint64_t)n << 1);
}

static int p_as_num(int64_t v, double* out) {
    if (p_is_int(v)) {
        *out = (double)p_unbox(v);
        return 1;
    }
    if (AURA_IS_FLOAT(v)) {
        *out = aura_rt_float_of(v);
        return 1;
    }
    return 0;
}

static int p_is_nil(int64_t v) {
    return v == AURA_V_VOID || v == AURA_V_UNSPEC;
}

static int p_is_ty(int64_t v, unsigned ty) {
    return (v & 3) == 1 && ((((uint64_t)v) >> 2) & 15u) == ty;
}

static int p_is_pair(int64_t v) {
    return p_is_ty(v, 0u);
}

static int64_t p_car(int64_t v) {
    int64_t out = 0;
    if (aura_rt_car(v, &out) != 0)
        return p_err("car: expected a pair");
    return out;
}

static int64_t p_cdr(int64_t v) {
    int64_t out = 0;
    if (aura_rt_cdr(v, &out) != 0)
        return p_err("cdr: expected a pair");
    return out;
}

static int64_t p_cons(int64_t a, int64_t b) {
    int64_t out = 0;
    if (aura_rt_cons(a, b, &out) != 0)
        return p_bare();
    return out;
}

static const char* p_bytes(int64_t v, size_t* n) {
    if (g_host.bytes == 0) {
        if (n != 0)
            *n = 0;
        return 0;
    }
    return g_host.bytes(v, n);
}

static int p_str_eq(int64_t a, int64_t b) {
    size_t na = 0;
    size_t nb = 0;
    const char* sa;
    const char* sb;
    if (!AURA_IS_STRING(a) || !AURA_IS_STRING(b))
        return 0;
    sa = p_bytes(a, &na);
    sb = p_bytes(b, &nb);
    return sa != 0 && sb != 0 && na == nb && memcmp(sa, sb, na) == 0;
}

static int p_eqv(int64_t a, int64_t b) {
    if (a == b)
        return 1;
    return p_str_eq(a, b);
}

static int p_equal(int64_t a, int64_t b, int depth);

static int p_equal(int64_t a, int64_t b, int depth) {
    uint32_t i;
    uint32_t na = 0;
    uint32_t nb = 0;
    if (a == b || p_str_eq(a, b))
        return 1;
    if (depth > 32)
        return 0;
    if (p_is_int(a) || AURA_IS_FLOAT(a) || p_is_int(b) || AURA_IS_FLOAT(b))
        return 0;
    if (p_is_pair(a) && p_is_pair(b)) {
        if (!p_equal(p_car(a), p_car(b), depth + 1))
            return 0;
        return p_equal(p_cdr(a), p_cdr(b), depth + 1);
    }
    if (p_is_ty(a, 3u) && p_is_ty(b, 3u)) {
        if (aura_rt_vec_len(a, &na) != 0 || aura_rt_vec_len(b, &nb) != 0 || na != nb)
            return 0;
        for (i = 0; i < na; ++i) {
            int64_t xa = 0;
            int64_t xb = 0;
            if (aura_rt_vec_ref(a, p_box((int64_t)i), &xa) != 0)
                return 0;
            if (aura_rt_vec_ref(b, p_box((int64_t)i), &xb) != 0)
                return 0;
            if (!p_equal(xa, xb, depth + 1))
                return 0;
        }
        return 1;
    }
    return 0;
}

static int p_keyword(int64_t v) {
    size_t n = 0;
    const char* s;
    if (!AURA_IS_SYMBOL(v))
        return 0;
    s = p_bytes(v, &n);
    return s != 0 && n > 0 && s[0] == ':';
}

static const char* p_type_name(int64_t v) {
    int64_t n;
    if (AURA_IS_FLOAT(v))
        return "Float";
    if (p_is_ty(v, 4u))
        return "Hash";
    if (p_is_ty(v, 3u))
        return "Vector";
    if (AURA_IS_STRING(v))
        return "String";
    if (p_is_pair(v))
        return "Pair";
    if (p_is_ty(v, 2u))
        return "Cell";
    if (p_is_ty(v, 1u))
        return "Closure";
    if (v == AURA_V_TRUE || v == AURA_V_FALSE)
        return "Bool";
    if (p_is_int(v)) {
        n = p_unbox(v);
        if (n == 0 || n == 1)
            return "Bool";
        return "Int";
    }
    if (p_keyword(v))
        return "Keyword";
    if (p_is_nil(v))
        return "Void";
    return "Unknown";
}

static int64_t p_call(int64_t fn, int64_t* args, uint32_t n) {
    if (g_host.call == 0)
        return p_bare();
    return g_host.call(fn, args, n);
}

static int64_t p_unary(int64_t* a, uint32_t n, double (*fn)(double)) {
    double d = 0.0;
    if (n < 1)
        return aura_rt_box_f64(0.0);
    if (!p_as_num(a[0], &d))
        return p_err("expected number");
    return aura_rt_box_f64(fn(d));
}

static double p_round_even(double d) {
    double whole = 0.0;
    double frac;
    double afrac;
    if (!isfinite(d))
        return d;
    frac = modf(d, &whole);
    afrac = fabs(frac);
    if (afrac < 0.5)
        return whole;
    if (afrac > 0.5)
        return whole + copysign(1.0, d);
    if (fmod(fabs(whole), 2.0) == 0.0)
        return whole;
    return whole + copysign(1.0, d);
}

static int64_t p_round(int64_t* a, uint32_t n) {
    double d = 0.0;
    double r;
    if (n < 1)
        return aura_rt_box_f64(0.0);
    if (p_is_int(a[0]))
        return a[0];
    if (!p_as_num(a[0], &d))
        return p_err("round: expected number");
    r = p_round_even(d);
    if (!isfinite(r) || r > (double)AURA_FIXNUM_MAX || r < (double)AURA_FIXNUM_MIN)
        return aura_rt_box_f64(r);
    return p_box((int64_t)r);
}

static int64_t p_exact_int(int64_t* a, uint32_t n, const char* msg) {
    double d;
    if (n < 1)
        return p_err(msg);
    if (p_is_int(a[0]))
        return a[0];
    if (!AURA_IS_FLOAT(a[0]))
        return p_err(msg);
    d = aura_rt_float_of(a[0]);
    if (!isfinite(d) || d >= (double)AURA_FIXNUM_MAX)
        return p_box(AURA_FIXNUM_MAX);
    if (d <= (double)AURA_FIXNUM_MIN)
        return p_box(AURA_FIXNUM_MIN);
    return p_box((int64_t)d);
}

static int64_t p_inexact(int64_t* a, uint32_t n, const char* msg) {
    double d = 0.0;
    if (n < 1)
        return p_err(msg);
    if (!p_as_num(a[0], &d))
        return p_err(msg);
    return aura_rt_box_f64(d);
}

static int64_t p_abs(int64_t* a, uint32_t n) {
    double d;
    int64_t v;
    if (n < 1)
        return p_err("abs: too few args");
    if (AURA_IS_FLOAT(a[0])) {
        d = aura_rt_float_of(a[0]);
        return aura_rt_box_f64(d < 0 ? -d : d);
    }
    if (!p_is_int(a[0]))
        return p_err("abs: expected number");
    v = p_unbox(a[0]);
    /* abs(-2^62) is 2^62, outside the fixnum domain. Saturate (#5157, #5558). */
    if (v == AURA_FIXNUM_MIN)
        return p_box(AURA_FIXNUM_MAX);
    if (v < 0)
        v = -v;
    return p_box(v);
}

static int64_t p_mod(int64_t* a, uint32_t n) {
    int64_t x;
    int64_t d;
    int64_t r;
    double dx;
    double dd;
    if (n < 2)
        return p_err("modulo: too few args");
    if (!p_as_num(a[0], &dx) || !p_as_num(a[1], &dd))
        return p_err("modulo: expected number");
    x = p_is_int(a[0]) ? p_unbox(a[0]) : (int64_t)dx;
    d = p_is_int(a[1]) ? p_unbox(a[1]) : (int64_t)dd;
    if (d == 0)
        return p_err("modulo: division by zero");
    r = x % d;
    if (r != 0 && ((r < 0) != (d < 0)))
        r += d;
    return p_box(r);
}

static int64_t p_gcd(int64_t* a, uint32_t n) {
    uint32_t i;
    int64_t r;
    int64_t x;
    int64_t y;
    int64_t t;
    double d;
    if (n < 1)
        return p_box(0);
    if (!p_as_num(a[0], &d))
        return p_err("gcd: expected number");
    r = p_is_int(a[0]) ? p_unbox(a[0]) : (int64_t)d;
    if (r < 0)
        r = -r;
    for (i = 1; i < n; ++i) {
        if (!p_as_num(a[i], &d))
            return p_err("gcd: expected number");
        y = p_is_int(a[i]) ? p_unbox(a[i]) : (int64_t)d;
        if (y < 0)
            y = -y;
        x = r;
        while (y != 0) {
            t = y;
            y = x % y;
            x = t;
        }
        r = x;
    }
    return p_box(r);
}

static int64_t p_lcm(int64_t* a, uint32_t n) {
    uint32_t i;
    int64_t r;
    int64_t g;
    int64_t y;
    int64_t x;
    int64_t t;
    double d;
    if (n < 1)
        return p_box(1);
    if (!p_as_num(a[0], &d))
        return p_err("lcm: expected number");
    r = p_is_int(a[0]) ? p_unbox(a[0]) : (int64_t)d;
    if (r < 0)
        r = -r;
    for (i = 1; i < n; ++i) {
        if (!p_as_num(a[i], &d))
            return p_err("lcm: expected number");
        y = p_is_int(a[i]) ? p_unbox(a[i]) : (int64_t)d;
        if (y < 0)
            y = -y;
        x = r;
        g = y;
        while (g != 0) {
            t = g;
            g = x % g;
            x = t;
        }
        if (x == 0)
            r = 0;
        else
            r = (r / x) * y;
    }
    return p_box(r < 0 ? -r : r);
}

static int64_t p_minmax(int64_t* a, uint32_t n, int take_max) {
    uint32_t i;
    int any_f = 0;
    double best;
    double d;
    int64_t ibest;
    if (n < 1)
        return p_box(0);
    for (i = 0; i < n; ++i) {
        if (AURA_IS_FLOAT(a[i]))
            any_f = 1;
        if (!p_as_num(a[i], &d))
            return p_err(take_max ? "max: expected number" : "min: expected number");
    }
    if (any_f) {
        if (!p_as_num(a[0], &best))
            return p_err("max: expected number");
        for (i = 1; i < n; ++i) {
            p_as_num(a[i], &d);
            if (take_max ? d > best : d < best)
                best = d;
        }
        return aura_rt_box_f64(best);
    }
    ibest = p_unbox(a[0]);
    for (i = 1; i < n; ++i) {
        int64_t v = p_unbox(a[i]);
        if (take_max ? v > ibest : v < ibest)
            ibest = v;
    }
    return p_box(ibest);
}

static int p_scalar(int64_t n) {
    return n >= 0 && n <= 0x10FFFF && !(n >= 0xD800 && n <= 0xDFFF);
}

static int64_t p_list_len(int64_t v, int* proper) {
    int64_t n = 0;
    *proper = 1;
    while (!p_is_nil(v)) {
        if (!p_is_pair(v) || n > 100000) {
            *proper = 0;
            return n;
        }
        v = p_cdr(v);
        n++;
    }
    return n;
}

static int64_t p_cxr(int64_t v, const char* ops) {
    int i;
    int n = (int)strlen(ops);
    for (i = n - 1; i >= 0; --i) {
        int64_t out = 0;
        int rc = ops[i] == 'a' ? aura_rt_car(v, &out) : aura_rt_cdr(v, &out);
        if (rc != 0)
            return p_void(); /* the evaluator's cxr yields void off-pair */
        v = out;
    }
    return v;
}

static int64_t p_reverse_n(int64_t* xs, uint32_t n) {
    int64_t acc = AURA_V_VOID;
    AuraRtFrame fr;
    int64_t slot[2];
    uint32_t i;
    slot[0] = acc;
    slot[1] = AURA_V_VOID;
    aura_rt_frame_push(&fr, slot, 2);
    for (i = 0; i < n; ++i)
        slot[1] = xs[i];
    for (i = 0; i < n; ++i) {
        slot[1] = xs[n - 1u - i];
        slot[0] = p_cons(slot[1], slot[0]);
        if (p_is_err(slot[0]))
            break;
    }
    acc = slot[0];
    aura_rt_frame_pop(&fr);
    return acc;
}

/* Issue #5681: grow the result buffer with the input instead of dropping
 * every element past PRIM_CAP. The buffer is a GC root frame while it is
 * live; realloc pops it first and memset keeps new slots readable as void. */
static int64_t* p_grow_i64(int64_t* buf, uint32_t* cap, uint32_t need) {
    uint32_t next;
    int64_t* grown;
    if (need <= *cap)
        return buf;
    next = *cap == 0 ? 64u : *cap;
    while (next < need)
        next *= 2u;
    grown = (int64_t*)realloc(buf, (size_t)next * sizeof *grown);
    if (grown == 0)
        return 0;
    memset(grown + *cap, 0, (size_t)(next - *cap) * sizeof *grown);
    *cap = next;
    return grown;
}

static int64_t p_map(int64_t* a, uint32_t n, int keep) {
    int64_t lists[4];
    int64_t* got = 0;
    uint32_t got_cap = 0;
    int64_t args[4];
    uint32_t count = 0;
    uint32_t i;
    uint32_t lists_n;
    AuraRtFrame fr;
    int frame_on = 0;
    int64_t slot[5];
    if (n < 2 || g_host.is_proc == 0 || !g_host.is_proc(a[0]))
        return p_err("map: expected (procedure list)");
    lists_n = n - 1u;
    if (lists_n > 4u)
        lists_n = 4u;
    for (i = 0; i < lists_n; ++i)
        lists[i] = a[i + 1u];
    for (;;) {
        int stop = 0;
        for (i = 0; i < lists_n; ++i) {
            if (!p_is_pair(lists[i]))
                stop = 1;
        }
        if (stop)
            break;
        for (i = 0; i < lists_n; ++i) {
            args[i] = p_car(lists[i]);
            lists[i] = p_cdr(lists[i]);
        }
        if (keep) {
            int64_t* grown;
            if (frame_on) {
                aura_rt_frame_pop(&fr);
                frame_on = 0;
            }
            grown = p_grow_i64(got, &got_cap, count + 1u);
            if (grown == 0) {
                free(got);
                return p_err("map: out of memory");
            }
            got = grown;
            aura_rt_frame_push(&fr, got, got_cap);
            frame_on = 1;
            slot[0] = a[0];
            for (i = 0; i < lists_n; ++i)
                slot[i + 1u] = args[i];
            got[count] = p_call(slot[0], slot + 1, lists_n);
            if (p_is_err(got[count])) {
                const int64_t err = got[count];
                aura_rt_frame_pop(&fr);
                free(got);
                return err;
            }
        } else {
            int64_t r = p_call(a[0], args, lists_n);
            if (p_is_err(r))
                return r;
        }
        count++;
    }
    if (!keep)
        return AURA_V_VOID;
    if (frame_on)
        aura_rt_frame_pop(&fr);
    {
        const int64_t out = p_reverse_n(got, count);
        free(got);
        return out;
    }
}

static int64_t p_filter(int64_t* a, uint32_t n) {
    int64_t lst;
    int64_t* got = 0;
    uint32_t got_cap = 0;
    uint32_t count = 0;
    int64_t arg;
    int64_t r;
    AuraRtFrame fr;
    int frame_on = 0;
    int64_t slot[1];
    if (n < 2)
        return p_err("filter: too few args");
    lst = a[1];
    while (p_is_pair(lst)) {
        int64_t* grown;
        arg = p_car(lst);
        slot[0] = a[0];
        if (frame_on)
            aura_rt_frame_pop(&fr);
        grown = p_grow_i64(got, &got_cap, count + 1u);
        if (grown == 0) {
            free(got);
            return p_err("filter: out of memory");
        }
        got = grown;
        aura_rt_frame_push(&fr, got, got_cap);
        frame_on = 1;
        r = p_call(slot[0], &arg, 1);
        if (p_is_err(r)) {
            aura_rt_frame_pop(&fr);
            free(got);
            return r;
        }
        if (r != AURA_V_FALSE)
            got[count++] = arg;
        lst = p_cdr(lst);
    }
    if (frame_on)
        aura_rt_frame_pop(&fr);
    {
        const int64_t out = p_reverse_n(got, count);
        free(got);
        return out;
    }
}

static int64_t p_foldl(int64_t* a, uint32_t n) {
    int64_t slot[4];
    AuraRtFrame fr;
    int64_t acc;
    if (n < 3)
        return p_err("foldl: too few args");
    slot[0] = a[0];
    slot[1] = a[1];
    slot[2] = a[2];
    slot[3] = AURA_V_VOID;
    aura_rt_frame_push(&fr, slot, 4);
    while (p_is_pair(slot[2])) {
        slot[3] = p_car(slot[2]);
        {
            int64_t args[2];
            args[0] = slot[1];
            args[1] = slot[3];
            slot[1] = p_call(slot[0], args, 2);
        }
        if (p_is_err(slot[1]))
            break;
        slot[2] = p_cdr(slot[2]);
    }
    acc = slot[1];
    aura_rt_frame_pop(&fr);
    return acc;
}

static int p_num_less(int64_t x, int64_t y) {
    double dx;
    double dy;
    int nx;
    int ny;
    if (p_is_int(x) && p_is_int(y))
        return p_unbox(x) < p_unbox(y);
    if (!p_as_num(x, &dx) || !p_as_num(y, &dy))
        return 0;
    nx = isnan(dx);
    ny = isnan(dy);
    if (nx || ny)
        return !nx && ny;
    return dx < dy;
}

static int64_t p_list_sort(int64_t* a, uint32_t n) {
    int64_t* buf = 0;
    int64_t lst;
    int64_t probe;
    int64_t less = AURA_V_VOID;
    int has_less = 0;
    int all_num = 1;
    int all_str = 1;
    uint32_t count = 0;
    uint32_t i;
    uint32_t j;
    AuraRtFrame fr;
    int frame_on = 0;
    if (n < 1 || n > 2)
        return p_err("list-sort: expected (list-sort list [less?])");
    lst = a[0];
    if (n == 2) {
        less = a[1];
        has_less = 1;
        if (g_host.is_proc != 0 && g_host.is_proc(a[0]) && !g_host.is_proc(a[1])) {
            lst = a[1];
            less = a[0];
        }
        if (g_host.is_proc == 0 || !g_host.is_proc(less))
            return p_err("list-sort: comparator must be a procedure");
    }
    /* Issue #5681: size the buffer from the list, not PRIM_CAP. A longer
     * list used to be reported as "not a proper list". */
    for (probe = lst; !p_is_nil(probe); probe = p_cdr(probe)) {
        if (!p_is_pair(probe))
            return p_err("list-sort: not a proper list");
        count++;
    }
    if (count > 0) {
        buf = (int64_t*)calloc((size_t)count, sizeof *buf);
        if (buf == 0)
            return p_err("list-sort: out of memory");
        aura_rt_frame_push(&fr, buf, count);
        frame_on = 1;
    }
    for (i = 0; i < count; ++i) {
        buf[i] = p_car(lst);
        if (!(p_is_int(buf[i]) || AURA_IS_FLOAT(buf[i])))
            all_num = 0;
        if (!AURA_IS_STRING(buf[i]))
            all_str = 0;
        lst = p_cdr(lst);
    }
    for (i = 1; i < count; ++i) {
        int64_t key = buf[i];
        j = i;
        while (j > 0) {
            int before;
            if (has_less) {
                int64_t args[2];
                int64_t r;
                args[0] = key;
                args[1] = buf[j - 1u];
                r = p_call(less, args, 2);
                if (p_is_err(r)) {
                    aura_rt_frame_pop(&fr);
                    return r;
                }
                before = r != AURA_V_FALSE;
            } else if (all_num) {
                before = p_num_less(key, buf[j - 1u]);
            } else if (all_str) {
                size_t na = 0;
                size_t nb = 0;
                const char* sa = p_bytes(key, &na);
                const char* sb = p_bytes(buf[j - 1u], &nb);
                before = sa != 0 && sb != 0 && strcmp(sa, sb) < 0;
            } else {
                aura_rt_frame_pop(&fr);
                return p_err("list-sort: elements must be all numbers or all strings");
            }
            if (!before)
                break;
            buf[j] = buf[j - 1u];
            j--;
        }
        buf[j] = key;
    }
    lst = p_reverse_n(buf, count);
    if (frame_on)
        aura_rt_frame_pop(&fr);
    free(buf);
    return lst;
}

static int64_t p_member(int64_t* a, uint32_t n, int by_eqv, int assoc) {
    int64_t lst;
    if (n < 2)
        return AURA_V_FALSE;
    lst = a[1];
    while (p_is_pair(lst)) {
        int64_t cell = p_car(lst);
        int hit;
        if (assoc) {
            if (!p_is_pair(cell)) {
                lst = p_cdr(lst);
                continue;
            }
            hit = p_eqv(p_car(cell), a[0]);
            if (hit)
                return cell;
        } else {
            hit = by_eqv ? p_eqv(cell, a[0]) : p_equal(cell, a[0], 0);
            if (hit)
                return lst;
        }
        lst = p_cdr(lst);
    }
    return AURA_V_FALSE;
}

static int64_t p_append(int64_t* a, uint32_t n) {
    int64_t* parts = 0;
    uint32_t cap = 0;
    uint32_t count = 0;
    uint32_t i;
    int64_t tail;
    AuraRtFrame fr;
    int frame_on = 0;
    if (n == 0)
        return AURA_V_VOID;
    tail = a[n - 1u];
    /* Issue #5681: append every pair of every argument, growing the part
     * buffer instead of stopping after 64 elements. */
    for (i = 0; i + 1u < n; ++i) {
        int64_t v = a[i];
        while (p_is_pair(v)) {
            int64_t* grown;
            if (frame_on) {
                aura_rt_frame_pop(&fr);
                frame_on = 0;
            }
            grown = p_grow_i64(parts, &cap, count + 1u);
            if (grown == 0) {
                free(parts);
                return p_err("append: out of memory");
            }
            parts = grown;
            aura_rt_frame_push(&fr, parts, cap);
            frame_on = 1;
            parts[count++] = p_car(v);
            v = p_cdr(v);
        }
    }
    {
        int64_t acc = tail;
        AuraRtFrame sfr;
        int64_t slot[2];
        slot[0] = acc;
        slot[1] = AURA_V_VOID;
        aura_rt_frame_push(&sfr, slot, 2);
        for (i = count; i > 0; --i) {
            slot[1] = parts[i - 1u];
            slot[0] = p_cons(slot[1], slot[0]);
            if (p_is_err(slot[0]))
                break;
        }
        acc = slot[0];
        aura_rt_frame_pop(&sfr);
        if (frame_on)
            aura_rt_frame_pop(&fr);
        free(parts);
        return acc;
    }
}

static int64_t p_drop(int64_t* a, uint32_t n) {
    int64_t v;
    int64_t k;
    if (n < 2)
        return p_err("drop: too few args");
    if (!p_is_int(a[1]) || p_unbox(a[1]) < 0)
        return p_err("drop: count must be a non-negative integer");
    k = p_unbox(a[1]);
    v = a[0];
    if (k == 0)
        return v;
    while (k > 0) {
        if (p_is_nil(v))
            return AURA_V_VOID;
        if (!p_is_pair(v))
            return p_err("drop: improper list");
        v = p_cdr(v);
        k--;
    }
    return v;
}

static int64_t p_take(int64_t* a, uint32_t n) {
    int64_t v;
    int64_t* got = 0;
    int64_t k;
    int64_t i;
    int proper = 0;
    int64_t len;
    AuraRtFrame fr;
    int frame_on = 0;
    if (n < 2 || !p_is_int(a[1]) || p_unbox(a[1]) < 0)
        return p_err("take: count must be a non-negative integer");
    k = p_unbox(a[1]);
    v = a[0];
    len = p_list_len(v, &proper);
    if (!proper || k > len)
        return p_err("take: list is shorter than count");
    if (k > 0) {
        got = (int64_t*)calloc((size_t)k, sizeof *got);
        if (got == 0)
            return p_err("take: out of memory");
        aura_rt_frame_push(&fr, got, (uint32_t)k);
        frame_on = 1;
    }
    for (i = 0; i < k; ++i) {
        got[i] = p_car(v);
        v = p_cdr(v);
    }
    if (frame_on)
        aura_rt_frame_pop(&fr);
    {
        const int64_t out = p_reverse_n(got, (uint32_t)k);
        free(got);
        return out;
    }
}

static int64_t p_set_pair(int64_t* a, uint32_t n, int set_car) {
    if (n < 2 || !p_is_pair(a[0]))
        return AURA_V_VOID;
    if (set_car)
        aura_rt_set_car(a[0], a[1]);
    else
        aura_rt_set_cdr(a[0], a[1]);
    return AURA_V_VOID;
}

static size_t p_utf8_off(const char* s, size_t n, size_t index) {
    size_t i = 0;
    size_t cp = 0;
    while (i < n && cp < index) {
        unsigned char c = (unsigned char)s[i];
        size_t step = 1;
        if ((c & 0xE0u) == 0xC0u)
            step = 2;
        else if ((c & 0xF0u) == 0xE0u)
            step = 3;
        else if ((c & 0xF8u) == 0xF0u)
            step = 4;
        if (i + step > n)
            step = 1;
        i += step;
        cp++;
    }
    return i;
}

static int64_t p_str_new(const char* text, size_t n) {
    if (g_host.string == 0)
        return p_bare();
    return g_host.string(text != 0 ? text : "", n);
}

static int64_t p_str_cmp(int64_t* a, uint32_t n, int kind) {
    size_t na = 0;
    size_t nb = 0;
    const char* sa;
    const char* sb;
    int cmp;
    if (n < 2 || !AURA_IS_STRING(a[0]) || !AURA_IS_STRING(a[1]))
        return AURA_V_FALSE;
    sa = p_bytes(a[0], &na);
    sb = p_bytes(a[1], &nb);
    if (sa == 0 || sb == 0)
        return AURA_V_FALSE;
    cmp = memcmp(sa, sb, na < nb ? na : nb);
    if (cmp == 0)
        cmp = na < nb ? -1 : (na > nb ? 1 : 0);
    if (kind == 0)
        return p_bool(cmp == 0);
    if (kind == 1)
        return p_bool(cmp < 0);
    if (kind == 2)
        return p_bool(cmp > 0);
    if (kind == 3)
        return p_bool(cmp <= 0);
    return p_bool(cmp >= 0);
}

/* Issue #5679: the result used to live in a 160-byte stack buffer, so any
 * append over 159 bytes failed. Grow a heap buffer instead; the host string
 * callback stores it in the image's dynamic pool. */
static int64_t p_string_append(int64_t* a, uint32_t n) {
    size_t used = 0;
    size_t cap = 64;
    char* buf;
    uint32_t i;
    buf = (char*)malloc(cap);
    if (buf == 0)
        return p_err("string-append: out of memory");
    buf[0] = 0;
    for (i = 0; i < n; ++i) {
        size_t len = 0;
        const char* s;
        if (!AURA_IS_STRING(a[i]))
            continue;
        s = p_bytes(a[i], &len);
        if (s == 0)
            continue;
        if (len > SIZE_MAX - used - 1u) {
            free(buf);
            return p_err("string-append: result too large");
        }
        if (used + len + 1u > cap) {
            size_t want = used + len + 1u;
            char* grown;
            while (cap < want)
                cap *= 2u;
            grown = (char*)realloc(buf, cap);
            if (grown == 0) {
                free(buf);
                return p_err("string-append: out of memory");
            }
            buf = grown;
        }
        memcpy(buf + used, s, len);
        used += len;
    }
    buf[used] = 0;
    {
        const int64_t out = p_str_new(buf, used);
        free(buf);
        return out;
    }
}

static int64_t p_substring(int64_t* a, uint32_t n) {
    size_t len = 0;
    size_t lo;
    size_t hi;
    const char* s;
    int64_t start;
    int64_t end;
    if (n < 3 || !AURA_IS_STRING(a[0]) || !p_is_int(a[1]) || !p_is_int(a[2]))
        return p_err("substring: expected (string start end)");
    s = p_bytes(a[0], &len);
    start = p_unbox(a[1]);
    end = p_unbox(a[2]);
    if (s == 0 || start < 0 || end < start)
        return p_err("substring: range");
    lo = p_utf8_off(s, len, (size_t)start);
    hi = p_utf8_off(s, len, (size_t)end);
    if (hi < lo || hi > len)
        return p_err("substring: range");
    return p_str_new(s + lo, hi - lo);
}

static int64_t p_string_hash(int64_t* a, uint32_t n) {
    size_t len = 0;
    const char* s;
    uint64_t h = 0xcbf29ce484222325ull;
    size_t i;
    int64_t code;
    if (n < 1 || !AURA_IS_STRING(a[0]))
        return p_err("string-hash: not a string");
    s = p_bytes(a[0], &len);
    if (s == 0)
        return p_err("string-hash: not a string");
    for (i = 0; i < len; ++i) {
        h ^= (unsigned char)s[i];
        h *= 0x100000001b3ull;
    }
    code = (int64_t)h;
    if (code > AURA_FIXNUM_MAX || code < AURA_FIXNUM_MIN)
        code ^= (int64_t)1 << 62;
    return p_box(code);
}

static int64_t p_string_index(int64_t* a, uint32_t n) {
    size_t hay_n = 0;
    size_t ndl_n = 0;
    size_t start = 0;
    size_t from;
    const char* hay;
    const char* ndl;
    size_t i;
    if (n < 2)
        return p_box(-1);
    /* The live interpreter returns -1 when the needle is not a string. */
    if (!AURA_IS_STRING(a[1]))
        return p_box(-1);
    if (!AURA_IS_STRING(a[0]))
        return p_box(-1);
    hay = p_bytes(a[0], &hay_n);
    ndl = p_bytes(a[1], &ndl_n);
    if (hay == 0 || ndl == 0)
        return p_box(-1);
    if (n > 2 && p_is_int(a[2]) && p_unbox(a[2]) > 0)
        start = (size_t)p_unbox(a[2]);
    from = p_utf8_off(hay, hay_n, start);
    if (ndl_n == 0)
        return p_box((int64_t)start);
    for (i = from; i + ndl_n <= hay_n; ++i) {
        if (memcmp(hay + i, ndl, ndl_n) == 0)
            return p_box((int64_t)aura_rt_utf8_count(hay, i));
    }
    return p_box(-1);
}

static int64_t p_string_join(int64_t* a, uint32_t n) {
    char buf[160];
    size_t used = 0;
    size_t dlen = 0;
    const char* delim;
    int64_t lst;
    int first = 1;
    if (n < 2 || !AURA_IS_STRING(a[1]))
        return AURA_V_FALSE;
    delim = p_bytes(a[1], &dlen);
    lst = a[0];
    buf[0] = 0;
    while (p_is_pair(lst)) {
        int64_t car = p_car(lst);
        size_t sl = 0;
        const char* s;
        if (AURA_IS_STRING(car)) {
            s = p_bytes(car, &sl);
            if (s != 0) {
                size_t add = sl + (first ? 0 : dlen);
                if (used + add >= sizeof buf)
                    return p_err("string-join: result does not fit");
                if (!first && delim != 0) {
                    memcpy(buf + used, delim, dlen);
                    used += dlen;
                }
                memcpy(buf + used, s, sl);
                used += sl;
                first = 0;
            }
        }
        lst = p_cdr(lst);
    }
    buf[used] = 0;
    return p_str_new(buf, used);
}

static int64_t p_string_list(int64_t* a, uint32_t n) {
    size_t len = 0;
    const char* s;
    int64_t cps[PRIM_CAP];
    size_t count = 0;
    size_t i = 0;
    if (n < 1 || !AURA_IS_STRING(a[0]))
        return AURA_V_FALSE;
    s = p_bytes(a[0], &len);
    if (s == 0)
        return AURA_V_FALSE;
    while (i < len && count < PRIM_CAP) {
        int cp = aura_rt_utf8_at(s, len, count);
        if (cp < 0)
            break;
        cps[count++] = p_box(cp);
        i = p_utf8_off(s, len, count);
    }
    return p_reverse_n(cps, (uint32_t)count);
}

static size_t p_utf8_put(char* out, size_t cap, uint32_t cp) {
    if (cp < 0x80u) {
        if (cap < 1)
            return 0;
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800u) {
        if (cap < 2)
            return 0;
        out[0] = (char)(0xC0u | (cp >> 6));
        out[1] = (char)(0x80u | (cp & 0x3Fu));
        return 2;
    }
    if (cp < 0x10000u) {
        if (cap < 3)
            return 0;
        out[0] = (char)(0xE0u | (cp >> 12));
        out[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        out[2] = (char)(0x80u | (cp & 0x3Fu));
        return 3;
    }
    if (cap < 4)
        return 0;
    out[0] = (char)(0xF0u | (cp >> 18));
    out[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
    out[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
    out[3] = (char)(0x80u | (cp & 0x3Fu));
    return 4;
}

static int64_t p_list_string(int64_t* a, uint32_t n) {
    char buf[160];
    size_t used = 0;
    int64_t v;
    if (n < 1)
        return AURA_V_FALSE;
    v = a[0];
    while (p_is_pair(v)) {
        int64_t car = p_car(v);
        if (p_is_int(car)) {
            size_t k = p_utf8_put(buf + used, sizeof buf - used - 1u, (uint32_t)p_unbox(car));
            if (k == 0)
                return p_err("list->string: result does not fit");
            used += k;
        } else if (AURA_IS_STRING(car)) {
            size_t sl = 0;
            const char* s = p_bytes(car, &sl);
            if (s != 0) {
                if (used + sl >= sizeof buf)
                    return p_err("list->string: result does not fit");
                memcpy(buf + used, s, sl);
                used += sl;
            }
        }
        v = p_cdr(v);
    }
    buf[used] = 0;
    return p_str_new(buf, used);
}

static int64_t p_string_fill(int64_t* a, uint32_t n) {
    size_t len = 0;
    const char* s;
    char buf[160];
    char fill;
    if (n < 2 || !AURA_IS_STRING(a[0]) || !p_is_int(a[1]))
        return AURA_V_VOID;
    s = p_bytes(a[0], &len);
    if (s == 0 || g_host.store == 0 || len >= sizeof buf)
        return AURA_V_VOID;
    fill = (char)p_unbox(a[1]);
    memset(buf, fill, len);
    buf[len] = 0;
    g_host.store(a[0], buf, len);
    return AURA_V_VOID;
}

static int p_f64_load(int64_t v, double* out, uint32_t* nout) {
    size_t len = 0;
    const char* s = p_bytes(v, &len);
    if (s == 0 || len % 8u != 0 || len / 8u > F64_CAP)
        return 0;
    *nout = (uint32_t)(len / 8u);
    if (*nout > 0)
        memcpy(out, s, len);
    return 1;
}

static int64_t p_f64_store(double* xs, uint32_t n) {
    char buf[F64_CAP * 8];
    if (g_host.string_mut == 0 || n > F64_CAP)
        return p_bare();
    if (n > 0)
        memcpy(buf, xs, (size_t)n * 8u);
    return g_host.string_mut(buf, (size_t)n * 8u);
}

static int64_t p_make_f64(int64_t* a, uint32_t n) {
    double fill = 0.0;
    double xs[F64_CAP];
    int64_t len;
    int64_t i;
    if (n < 1 || !p_is_int(a[0]) || p_unbox(a[0]) < 0 || p_unbox(a[0]) > F64_CAP)
        return p_err("make-f64vector: expected a length in [0, 19]");
    if (n > 1 && !p_as_num(a[1], &fill))
        return p_err("make-f64vector: fill must be a number");
    len = p_unbox(a[0]);
    for (i = 0; i < len; ++i)
        xs[i] = fill;
    return p_f64_store(xs, (uint32_t)len);
}

static int64_t p_f64_mut(int64_t dst, const double* xs, uint32_t n) {
    char buf[F64_CAP * 8];
    if (g_host.store == 0 || n > F64_CAP)
        return p_err("f64vector: store");
    if (n > 0)
        memcpy(buf, xs, (size_t)n * 8u);
    if (g_host.store(dst, buf, (size_t)n * 8u) != 0)
        return p_err("f64vector: store");
    return AURA_V_VOID;
}

static uint32_t p_hash_id(int64_t v) {
    if (!p_is_ty(v, 4u))
        return UINT32_MAX;
    return (uint32_t)((uint64_t)v >> 6);
}

struct PrimListBuild {
    int64_t* slot;
    uint32_t n;
    int keys;
};

static void p_hash_collect(int64_t key, int64_t val, void* ctx) {
    struct PrimListBuild* b = ctx;
    if (b->n >= PRIM_CAP)
        return;
    b->slot[b->n++] = b->keys ? key : val;
}

static int64_t p_hash_list(int64_t h, int keys) {
    int64_t buf[PRIM_CAP];
    struct PrimListBuild b;
    AuraRtFrame fr;
    uint32_t id = p_hash_id(h);
    memset(buf, 0, sizeof buf);
    b.slot = buf;
    b.n = 0;
    b.keys = keys;
    if (id == UINT32_MAX)
        return AURA_V_VOID;
    aura_rt_frame_push(&fr, buf, PRIM_CAP);
    aura_rt_hash_each_id(id, p_hash_collect, &b);
    h = p_reverse_n(buf, b.n);
    aura_rt_frame_pop(&fr);
    return h;
}

static int64_t p_hash_alist(int64_t h) {
    int64_t keys[PRIM_CAP];
    int64_t vals[PRIM_CAP];
    struct PrimListBuild bk;
    struct PrimListBuild bv;
    AuraRtFrame fr;
    int64_t both[PRIM_CAP * 2];
    uint32_t id = p_hash_id(h);
    uint32_t i;
    int64_t acc;
    if (id == UINT32_MAX)
        return AURA_V_VOID;
    memset(both, 0, sizeof both);
    bk.slot = keys;
    bk.n = 0;
    bk.keys = 1;
    bv.slot = vals;
    bv.n = 0;
    bv.keys = 0;
    aura_rt_frame_push(&fr, both, PRIM_CAP * 2);
    aura_rt_hash_each_id(id, p_hash_collect, &bk);
    aura_rt_hash_each_id(id, p_hash_collect, &bv);
    for (i = 0; i < bk.n && i < PRIM_CAP; ++i) {
        both[i] = keys[i];
        both[PRIM_CAP + i] = vals[i];
    }
    acc = AURA_V_VOID;
    for (i = bk.n; i > 0; --i) {
        int64_t pair = p_cons(both[i - 1u], both[PRIM_CAP + i - 1u]);
        acc = p_cons(pair, acc);
    }
    aura_rt_frame_pop(&fr);
    return acc;
}

static int64_t p_imm_new(int64_t spine) {
    uint32_t id;
    if (g_imm_n >= IMM_CAP)
        return p_bare();
    id = g_imm_n++;
    g_imm[id] = spine;
    return (int64_t)((((uint64_t)id) << 6) | ((uint64_t)IMM_TY << 2) | 1ull);
}

static int p_imm_spine(int64_t v, int64_t* out) {
    uint32_t id;
    if (!p_is_ty(v, IMM_TY))
        return 0;
    id = (uint32_t)((uint64_t)v >> 6);
    if (id >= g_imm_n)
        return 0;
    *out = g_imm[id];
    return 1;
}

static int p_key_eq(int64_t a, int64_t b) {
    return a == b || p_str_eq(a, b);
}

static int64_t p_ihash_set(int64_t* a, uint32_t n, int remove) {
    int64_t spine = AURA_V_VOID;
    int64_t slot[PRIM_CAP];
    uint32_t count = 0;
    uint32_t i;
    int64_t built;
    AuraRtFrame fr;
    int64_t key;
    int64_t val = AURA_V_VOID;
    if (n < 2 || !p_imm_spine(a[0], &spine))
        return p_err("ihash: expected an immutable-hash");
    key = a[1];
    if (!remove && n > 2)
        val = a[2];
    while (p_is_pair(spine) && count < PRIM_CAP) {
        int64_t cell = p_car(spine);
        if (p_is_pair(cell) && !p_key_eq(p_car(cell), key))
            slot[count++] = cell;
        spine = p_cdr(spine);
    }
    aura_rt_frame_push(&fr, slot, count == 0 ? 1u : count);
    built = AURA_V_VOID;
    for (i = count; i > 0; --i)
        built = p_cons(slot[i - 1u], built);
    if (!remove)
        built = p_cons(p_cons(key, val), built);
    built = p_imm_new(built);
    aura_rt_frame_pop(&fr);
    return built;
}

static void p_dat(char* buf, size_t cap, size_t* used, int64_t v, int depth) {
    char tmp[64];
    size_t len = 0;
    const char* s;
    int first;
    if (*used >= cap)
        return;
    if (depth <= 0) {
        return;
    }
    if (p_is_int(v)) {
        snprintf(tmp, sizeof tmp, "%lld", (long long)p_unbox(v));
        s = tmp;
        len = strlen(s);
    } else if (AURA_IS_FLOAT(v)) {
        aura_rt_format_float(tmp, sizeof tmp, aura_rt_float_of(v));
        s = tmp;
        len = strlen(s);
    } else if (v == AURA_V_TRUE) {
        s = "#t";
        len = 2;
    } else if (v == AURA_V_FALSE) {
        s = "#f";
        len = 2;
    } else if (p_is_nil(v)) {
        s = "()";
        len = 2;
    } else if (AURA_IS_STRING(v) || AURA_IS_SYMBOL(v)) {
        s = p_bytes(v, &len);
        if (AURA_IS_STRING(v)) {
            if (*used + 1 < cap)
                buf[(*used)++] = '"';
            if (s != 0 && *used + len < cap) {
                memcpy(buf + *used, s, len);
                *used += len;
            }
            if (*used + 1 < cap)
                buf[(*used)++] = '"';
            buf[*used] = 0;
            return;
        }
        if (s == 0)
            return;
    } else if (p_is_pair(v)) {
        if (*used + 1 < cap)
            buf[(*used)++] = '(';
        first = 1;
        while (p_is_pair(v) && depth > 0) {
            if (!first && *used + 1 < cap)
                buf[(*used)++] = ' ';
            first = 0;
            p_dat(buf, cap, used, p_car(v), depth - 1);
            v = p_cdr(v);
        }
        if (!p_is_nil(v) && *used + 3 < cap) {
            memcpy(buf + *used, " . ", 3);
            *used += 3;
            p_dat(buf, cap, used, v, depth - 1);
        }
        if (*used + 1 < cap)
            buf[(*used)++] = ')';
        buf[*used] = 0;
        return;
    } else if (p_is_ty(v, 3u)) {
        uint32_t vn = 0;
        uint32_t i;
        if (*used + 2 < cap) {
            buf[(*used)++] = '#';
            buf[(*used)++] = '(';
        }
        if (aura_rt_vec_len(v, &vn) == 0) {
            for (i = 0; i < vn; ++i) {
                int64_t item = 0;
                if (i && *used + 1 < cap)
                    buf[(*used)++] = ' ';
                if (aura_rt_vec_ref(v, p_box((int64_t)i), &item) == 0)
                    p_dat(buf, cap, used, item, depth - 1);
            }
        }
        if (*used + 1 < cap)
            buf[(*used)++] = ')';
        buf[*used] = 0;
        return;
    } else {
        s = "#<value>";
        len = 8;
    }
    if (s != 0 && *used + len < cap) {
        memcpy(buf + *used, s, len);
        *used += len;
        buf[*used] = 0;
    }
}

static int64_t p_apply(int64_t* a, uint32_t n) {
    int64_t buf[PRIM_CAP];
    uint32_t count = 0;
    uint32_t i;
    int64_t rest;
    if (n < 2)
        return AURA_V_VOID;
    for (i = 1; i + 1u < n && count < PRIM_CAP; ++i)
        buf[count++] = a[i];
    rest = a[n - 1u];
    while (p_is_pair(rest) && count < PRIM_CAP) {
        buf[count++] = p_car(rest);
        rest = p_cdr(rest);
    }
    return p_call(a[0], buf, count);
}

static int p_ascii_letter(int64_t n, int upper) {
    if (upper)
        return n >= 65 && n <= 90;
    return n >= 97 && n <= 122;
}

/* Issue #5682: pure primitives the interpreter registers but lib/rt did
 * not implement, so AOT-C refused programs that use them. */
static int64_t p_bitwise(int64_t* a, uint32_t n, int op) {
    int64_t acc;
    uint32_t i;
    if (op == 3) {
        if (n == 0 || !p_is_int(a[0]))
            return p_err("bitwise-not: expected an integer");
        return p_box(~p_unbox(a[0]));
    }
    if (n == 0)
        return p_box(op == 1 ? 0 : -1);
    if (!p_is_int(a[0]))
        return p_err("bitwise: expected integers");
    acc = p_unbox(a[0]);
    for (i = 1; i < n; ++i) {
        if (!p_is_int(a[i]))
            return p_err("bitwise: expected integers");
        if (op == 0)
            acc &= p_unbox(a[i]);
        else if (op == 1)
            acc |= p_unbox(a[i]);
        else
            acc ^= p_unbox(a[i]);
    }
    return p_box(acc);
}

static int64_t p_bit_count(int64_t* a, uint32_t n) {
    uint64_t v;
    int count = 0;
    if (n == 0 || !p_is_int(a[0]))
        return p_err("bit-count: expected an integer");
    v = (uint64_t)p_unbox(a[0]);
    while (v != 0) {
        v &= v - 1u;
        count++;
    }
    return p_box(count);
}

static int64_t p_integer_length(int64_t* a, uint32_t n) {
    uint64_t v;
    int len = 0;
    if (n == 0 || !p_is_int(a[0]))
        return p_err("integer-length: expected an integer");
    v = (uint64_t)p_unbox(a[0]);
    if (p_unbox(a[0]) < 0)
        v = ~v;
    while (v != 0) {
        v >>= 1;
        len++;
    }
    return p_box(len);
}

static int64_t p_arithmetic_shift(int64_t* a, uint32_t n) {
    int64_t count;
    if (n < 2 || !p_is_int(a[0]) || !p_is_int(a[1]))
        return p_err("arithmetic-shift: expected (int count)");
    count = p_unbox(a[1]);
    if (count >= 64 || count <= -64)
        return p_err("arithmetic-shift: shift out of range");
    if (count >= 0)
        return p_box((int64_t)((uint64_t)p_unbox(a[0]) << (uint32_t)count));
    return p_box(p_unbox(a[0]) >> (uint32_t)(-count));
}

static int64_t p_string_case(int64_t* a, uint32_t n, int upper) {
    const char* s;
    size_t len = 0;
    size_t i;
    char* buf;
    int64_t out;
    if (n == 0 || !AURA_IS_STRING(a[0]))
        return p_err(upper ? "string-upcase: not a string" : "string-downcase: not a string");
    s = p_bytes(a[0], &len);
    if (s == 0)
        return p_err(upper ? "string-upcase: not a string" : "string-downcase: not a string");
    buf = (char*)malloc(len == 0 ? 1u : len);
    if (buf == 0)
        return p_err("string-case: out of memory");
    for (i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)s[i];
        if (upper && c >= 'a' && c <= 'z')
            c = (unsigned char)(c - 32u);
        else if (!upper && c >= 'A' && c <= 'Z')
            c = (unsigned char)(c + 32u);
        buf[i] = (char)c;
    }
    out = p_str_new(buf, len);
    free(buf);
    return out;
}

static int64_t p_string_fnv1_32(int64_t* a, uint32_t n) {
    const char* s;
    size_t len = 0;
    size_t i = 0;
    uint32_t h = 2166136261u;
    if (n == 0 || !AURA_IS_STRING(a[0]))
        return p_err("string-fnv1-32: expected a string");
    s = p_bytes(a[0], &len);
    if (s == 0)
        return p_err("string-fnv1-32: expected a string");
    /* The evaluator hashes code points with FNV-1 (add-then-multiply), not
     * bytes with FNV-1a; match it so the faces agree. */
    while (i < len) {
        const unsigned char* b = (const unsigned char*)s;
        unsigned char c = b[i];
        uint32_t cp;
        size_t step = 1;
        if (c < 0x80u) {
            cp = c;
        } else if ((c & 0xE0u) == 0xC0u && i + 1u < len) {
            cp = (uint32_t)(c & 0x1Fu) << 6u | (uint32_t)(b[i + 1u] & 0x3Fu);
            step = 2;
        } else if ((c & 0xF0u) == 0xE0u && i + 2u < len) {
            cp = (uint32_t)(c & 0x0Fu) << 12u | (uint32_t)(b[i + 1u] & 0x3Fu) << 6u |
                 (uint32_t)(b[i + 2u] & 0x3Fu);
            step = 3;
        } else if ((c & 0xF8u) == 0xF0u && i + 3u < len) {
            cp = (uint32_t)(c & 0x07u) << 18u | (uint32_t)(b[i + 1u] & 0x3Fu) << 12u |
                 (uint32_t)(b[i + 2u] & 0x3Fu) << 6u | (uint32_t)(b[i + 3u] & 0x3Fu);
            step = 4;
        } else {
            cp = c;
        }
        h = (h + cp) * 16777619u;
        i += step;
    }
    return p_box((int64_t)h);
}

static int p_is_space_byte(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

static int64_t p_string_split_words(int64_t* a, uint32_t n) {
    const char* s;
    size_t len = 0;
    size_t i = 0;
    size_t count = 0;
    size_t* starts = 0;
    size_t* lens = 0;
    int64_t acc = AURA_V_VOID;
    AuraRtFrame fr;
    int64_t slot[2];
    if (n == 0 || !AURA_IS_STRING(a[0]))
        return p_err("string-split-words: expected a string");
    s = p_bytes(a[0], &len);
    if (s == 0)
        return p_err("string-split-words: expected a string");
    while (i < len) {
        size_t start;
        size_t* grown;
        while (i < len && p_is_space_byte((unsigned char)s[i]))
            i++;
        if (i >= len)
            break;
        start = i;
        while (i < len && !p_is_space_byte((unsigned char)s[i]))
            i++;
        grown = (size_t*)realloc(starts, (count + 1u) * sizeof *grown);
        if (grown == 0) {
            free(starts);
            free(lens);
            return p_err("string-split-words: out of memory");
        }
        starts = grown;
        grown = (size_t*)realloc(lens, (count + 1u) * sizeof *grown);
        if (grown == 0) {
            free(starts);
            free(lens);
            return p_err("string-split-words: out of memory");
        }
        lens = grown;
        starts[count] = start;
        lens[count] = i - start;
        count++;
    }
    slot[0] = acc;
    slot[1] = AURA_V_VOID;
    aura_rt_frame_push(&fr, slot, 2);
    for (i = count; i > 0; --i) {
        slot[1] = p_str_new(s + starts[i - 1u], lens[i - 1u]);
        slot[0] = p_cons(slot[1], slot[0]);
        if (p_is_err(slot[0]))
            break;
    }
    acc = slot[0];
    aura_rt_frame_pop(&fr);
    free(starts);
    free(lens);
    return acc;
}

/* Issue #5690: wall/steady clocks for the AOT image. Same semantics as
 * the evaluator: current-time is seconds, the other two are milliseconds
 * (monotonic-ms uses CLOCK_MONOTONIC, current-time-ms CLOCK_REALTIME). */
static int64_t p_wall_seconds(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0)
        return p_err("current-time: clock_gettime failed");
    return p_box((int64_t)ts.tv_sec);
}

static int64_t p_clock_ms(int monotonic) {
    struct timespec ts;
    if (clock_gettime(monotonic ? CLOCK_MONOTONIC : CLOCK_REALTIME, &ts) != 0)
        return p_err(monotonic ? "monotonic-ms: clock_gettime failed"
                               : "current-time-ms: clock_gettime failed");
    return p_box((int64_t)ts.tv_sec * 1000 + (int64_t)ts.tv_nsec / 1000000);
}

static int64_t p_dispatch(const char* name, int64_t* a, uint32_t n) {
    if (strcmp(name, "current-time") == 0)
        return p_wall_seconds();
    if (strcmp(name, "current-time-ms") == 0)
        return p_clock_ms(0);
    if (strcmp(name, "monotonic-ms") == 0)
        return p_clock_ms(1);
    if (strcmp(name, "bitwise-and") == 0)
        return p_bitwise(a, n, 0);
    if (strcmp(name, "bitwise-ior") == 0)
        return p_bitwise(a, n, 1);
    if (strcmp(name, "bitwise-xor") == 0)
        return p_bitwise(a, n, 2);
    if (strcmp(name, "bitwise-not") == 0)
        return p_bitwise(a, n, 3);
    if (strcmp(name, "bit-count") == 0)
        return p_bit_count(a, n);
    if (strcmp(name, "integer-length") == 0)
        return p_integer_length(a, n);
    if (strcmp(name, "arithmetic-shift") == 0)
        return p_arithmetic_shift(a, n);
    if (strcmp(name, "string-upcase") == 0)
        return p_string_case(a, n, 1);
    if (strcmp(name, "string-downcase") == 0)
        return p_string_case(a, n, 0);
    if (strcmp(name, "string-fnv1-32") == 0)
        return p_string_fnv1_32(a, n);
    if (strcmp(name, "string-split-words") == 0)
        return p_string_split_words(a, n);
    if (strcmp(name, "caaaar") == 0)
        return n ? p_cxr(a[0], "aaaa") : p_err("cxr");
    if (strcmp(name, "caaadr") == 0)
        return n ? p_cxr(a[0], "aaad") : p_err("cxr");
    if (strcmp(name, "caadar") == 0)
        return n ? p_cxr(a[0], "aada") : p_err("cxr");
    if (strcmp(name, "caaddr") == 0)
        return n ? p_cxr(a[0], "aadd") : p_err("cxr");
    if (strcmp(name, "cadaar") == 0)
        return n ? p_cxr(a[0], "adaa") : p_err("cxr");
    if (strcmp(name, "cadadr") == 0)
        return n ? p_cxr(a[0], "adad") : p_err("cxr");
    if (strcmp(name, "caddar") == 0)
        return n ? p_cxr(a[0], "adda") : p_err("cxr");
    if (strcmp(name, "cadddr") == 0)
        return n ? p_cxr(a[0], "addd") : p_err("cxr");
    if (strcmp(name, "cdaaar") == 0)
        return n ? p_cxr(a[0], "daaa") : p_err("cxr");
    if (strcmp(name, "cdaadr") == 0)
        return n ? p_cxr(a[0], "daad") : p_err("cxr");
    if (strcmp(name, "cdadar") == 0)
        return n ? p_cxr(a[0], "dada") : p_err("cxr");
    if (strcmp(name, "cdaddr") == 0)
        return n ? p_cxr(a[0], "dadd") : p_err("cxr");
    if (strcmp(name, "cddaar") == 0)
        return n ? p_cxr(a[0], "ddaa") : p_err("cxr");
    if (strcmp(name, "cddadr") == 0)
        return n ? p_cxr(a[0], "ddad") : p_err("cxr");
    if (strcmp(name, "cdddar") == 0)
        return n ? p_cxr(a[0], "ddda") : p_err("cxr");
    if (strcmp(name, "cddddr") == 0)
        return n ? p_cxr(a[0], "dddd") : p_err("cxr");
    if (strcmp(name, "abs") == 0)
        return p_abs(a, n);
    if (strcmp(name, "acos") == 0)
        return p_unary(a, n, acos);
    if (strcmp(name, "asin") == 0)
        return p_unary(a, n, asin);
    if (strcmp(name, "atan") == 0)
        return p_unary(a, n, atan);
    if (strcmp(name, "ceil") == 0 || strcmp(name, "ceiling") == 0)
        return p_unary(a, n, ceil);
    if (strcmp(name, "cos") == 0)
        return p_unary(a, n, cos);
    if (strcmp(name, "sin") == 0)
        return p_unary(a, n, sin);
    if (strcmp(name, "tan") == 0)
        return p_unary(a, n, tan);
    if (strcmp(name, "exp") == 0)
        return p_unary(a, n, exp);
    if (strcmp(name, "log") == 0)
        return p_unary(a, n, log);
    if (strcmp(name, "log10") == 0)
        return p_unary(a, n, log10);
    if (strcmp(name, "sqrt") == 0)
        return p_unary(a, n, sqrt);
    if (strcmp(name, "floor") == 0)
        return p_unary(a, n, floor);
    if (strcmp(name, "trunc") == 0 || strcmp(name, "truncate") == 0)
        return p_unary(a, n, trunc);
    if (strcmp(name, "round") == 0)
        return p_round(a, n);
    if (strcmp(name, "pow") == 0) {
        double x = 0.0;
        double y = 0.0;
        if (n < 2)
            return aura_rt_box_f64(0.0);
        if (!p_as_num(a[0], &x) || !p_as_num(a[1], &y))
            return p_err("pow: expected number");
        return aura_rt_box_f64(pow(x, y));
    }
    if (strcmp(name, "exact") == 0 || strcmp(name, "inexact->exact") == 0)
        return p_exact_int(a, n, "exact: expected number");
    if (strcmp(name, "inexact") == 0 || strcmp(name, "exact->inexact") == 0)
        return p_inexact(a, n, "inexact: expected number");
    if (strcmp(name, "exact?") == 0)
        return p_bool(n > 0 && p_is_int(a[0]));
    if (strcmp(name, "inexact?") == 0 || strcmp(name, "float?") == 0)
        return p_bool(n > 0 && AURA_IS_FLOAT(a[0]));
    if (strcmp(name, "integer?") == 0) {
        double d;
        if (n < 1)
            return AURA_V_FALSE;
        if (p_is_int(a[0]))
            return AURA_V_TRUE;
        if (AURA_IS_FLOAT(a[0])) {
            d = aura_rt_float_of(a[0]);
            return p_bool(isfinite(d) && trunc(d) == d);
        }
        return AURA_V_FALSE;
    }
    if (strcmp(name, "number?") == 0) {
        double d;
        return p_bool(n > 0 && p_as_num(a[0], &d));
    }
    if (strcmp(name, "modulo") == 0 || strcmp(name, "mod") == 0)
        return p_mod(a, n);
    if (strcmp(name, "gcd") == 0)
        return p_gcd(a, n);
    if (strcmp(name, "lcm") == 0)
        return p_lcm(a, n);
    if (strcmp(name, "max") == 0)
        return p_minmax(a, n, 1);
    if (strcmp(name, "min") == 0)
        return p_minmax(a, n, 0);
    if (strcmp(name, "equal?") == 0)
        return p_bool(n >= 2 && p_equal(a[0], a[1], 0));
    if (strcmp(name, "append") == 0)
        return p_append(a, n);
    if (strcmp(name, "assv") == 0)
        return p_member(a, n, 1, 1);
    if (strcmp(name, "member") == 0)
        return p_member(a, n, 0, 0);
    if (strcmp(name, "memv") == 0)
        return p_member(a, n, 1, 0);
    if (strcmp(name, "caaar") == 0)
        return n ? p_cxr(a[0], "aaa") : p_err("cxr");
    if (strcmp(name, "caadr") == 0)
        return n ? p_cxr(a[0], "aad") : p_err("cxr");
    if (strcmp(name, "caar") == 0)
        return n ? p_cxr(a[0], "aa") : p_err("cxr");
    if (strcmp(name, "cadar") == 0)
        return n ? p_cxr(a[0], "ada") : p_err("cxr");
    if (strcmp(name, "caddr") == 0)
        return n ? p_cxr(a[0], "add") : p_err("cxr");
    if (strcmp(name, "cadr") == 0)
        return n ? p_cxr(a[0], "ad") : p_err("cxr");
    if (strcmp(name, "cdaar") == 0)
        return n ? p_cxr(a[0], "daa") : p_err("cxr");
    if (strcmp(name, "cdadr") == 0)
        return n ? p_cxr(a[0], "dad") : p_err("cxr");
    if (strcmp(name, "cdar") == 0)
        return n ? p_cxr(a[0], "da") : p_err("cxr");
    if (strcmp(name, "cddar") == 0)
        return n ? p_cxr(a[0], "dda") : p_err("cxr");
    if (strcmp(name, "cdddr") == 0)
        return n ? p_cxr(a[0], "ddd") : p_err("cxr");
    if (strcmp(name, "cddr") == 0)
        return n ? p_cxr(a[0], "dd") : p_err("cxr");
    if (strcmp(name, "filter") == 0)
        return p_filter(a, n);
    if (strcmp(name, "foldl") == 0)
        return p_foldl(a, n);
    if (strcmp(name, "for-each") == 0)
        return p_map(a, n, 0);
    if (strcmp(name, "map") == 0)
        return p_map(a, n, 1);
    if (strcmp(name, "list->string") == 0)
        return p_list_string(a, n);
    if (strcmp(name, "list->vector") == 0) {
        int64_t got[PRIM_CAP];
        int64_t v = n ? a[0] : AURA_V_VOID;
        uint32_t c = 0;
        int64_t out = 0;
        while (p_is_pair(v) && c < PRIM_CAP) {
            got[c++] = p_car(v);
            v = p_cdr(v);
        }
        if (aura_rt_vec_new(got, c, &out) != 0)
            return p_bare();
        return out;
    }
    if (strcmp(name, "list-ref") == 0) {
        int64_t v;
        int64_t i;
        if (n < 2 || !p_is_int(a[1]) || p_unbox(a[1]) < 0)
            return p_err("list-ref");
        v = a[0];
        i = p_unbox(a[1]);
        while (i > 0 && p_is_pair(v)) {
            v = p_cdr(v);
            i--;
        }
        if (!p_is_pair(v))
            return p_err("list-ref");
        return p_car(v);
    }
    if (strcmp(name, "list-sort") == 0)
        return p_list_sort(a, n);
    if (strcmp(name, "list?") == 0) {
        int proper = 0;
        if (n < 1)
            return AURA_V_FALSE;
        p_list_len(a[0], &proper);
        return p_bool(proper);
    }
    if (strcmp(name, "reverse") == 0) {
        /* p_reverse_n keeps encounter order for map/filter. Reverse conses
         * the other way: the first element becomes the last. */
        int64_t v = n ? a[0] : AURA_V_VOID;
        AuraRtFrame fr;
        int64_t slot[2];
        slot[0] = AURA_V_VOID;
        slot[1] = AURA_V_VOID;
        aura_rt_frame_push(&fr, slot, 2);
        /* Issue #5681: no fixed cap — the list length is the loop bound. */
        while (p_is_pair(v)) {
            slot[1] = p_car(v);
            slot[0] = p_cons(slot[1], slot[0]);
            if (p_is_err(slot[0]))
                break;
            v = p_cdr(v);
        }
        v = slot[0];
        aura_rt_frame_pop(&fr);
        return v;
    }
    if (strcmp(name, "set-car!") == 0)
        return p_set_pair(a, n, 1);
    if (strcmp(name, "set-cdr!") == 0)
        return p_set_pair(a, n, 0);
    if (strcmp(name, "drop") == 0)
        return p_drop(a, n);
    if (strcmp(name, "take") == 0)
        return p_take(a, n);
    if (strcmp(name, "apply") == 0)
        return p_apply(a, n);
    if (strcmp(name, "char?") == 0)
        return p_bool(n > 0 && p_is_int(a[0]) && p_scalar(p_unbox(a[0])));
    if (strcmp(name, "char=?") == 0)
        return p_bool(n >= 2 && p_is_int(a[0]) && p_is_int(a[1]) && p_unbox(a[0]) == p_unbox(a[1]));
    if (strcmp(name, "char<?") == 0)
        return p_bool(n >= 2 && p_is_int(a[0]) && p_is_int(a[1]) && p_unbox(a[0]) < p_unbox(a[1]));
    if (strcmp(name, "char->integer") == 0 || strcmp(name, "integer->char") == 0)
        return (n > 0 && p_is_int(a[0])) ? a[0] : p_box(0);
    if (strcmp(name, "char-alphabetic?") == 0)
        return p_bool(n > 0 && p_is_int(a[0]) &&
                      (p_ascii_letter(p_unbox(a[0]), 1) || p_ascii_letter(p_unbox(a[0]), 0)));
    if (strcmp(name, "char-numeric?") == 0)
        return p_bool(n > 0 && p_is_int(a[0]) && p_unbox(a[0]) >= 48 && p_unbox(a[0]) <= 57);
    if (strcmp(name, "char-whitespace?") == 0) {
        int64_t c = n > 0 && p_is_int(a[0]) ? p_unbox(a[0]) : -1;
        return p_bool(c == 32 || (c >= 9 && c <= 13));
    }
    if (strcmp(name, "char-upcase") == 0) {
        int64_t c;
        if (n < 1 || !p_is_int(a[0]))
            return AURA_V_FALSE;
        c = p_unbox(a[0]);
        if (p_ascii_letter(c, 0))
            c -= 32;
        return p_box(c);
    }
    if (strcmp(name, "char-downcase") == 0) {
        int64_t c;
        if (n < 1 || !p_is_int(a[0]))
            return AURA_V_FALSE;
        c = p_unbox(a[0]);
        if (p_ascii_letter(c, 1))
            c += 32;
        return p_box(c);
    }
    if (strcmp(name, "char-ready?") == 0) {
        struct pollfd pfd;
        if (g_host.is_error != 0) {
            /* readable, including hangup, matches the interpreter poll */
        }
        memset(&pfd, 0, sizeof pfd);
        pfd.fd = STDIN_FILENO;
        pfd.events = POLLIN;
        if (poll(&pfd, 1, 0) > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR)) != 0)
            return AURA_V_TRUE;
        return AURA_V_FALSE;
    }
    if (strcmp(name, "string->list") == 0)
        return p_string_list(a, n);
    if (strcmp(name, "string-append") == 0)
        return p_string_append(a, n);
    if (strcmp(name, "string-byte-length") == 0) {
        size_t len = 0;
        if (n < 1 || !AURA_IS_STRING(a[0]) || p_bytes(a[0], &len) == 0)
            return p_box(0);
        return p_box((int64_t)len);
    }
    if (strcmp(name, "string-copy") == 0)
        return n > 0 ? a[0] : AURA_V_FALSE;
    if (strcmp(name, "string-fill!") == 0)
        return p_string_fill(a, n);
    if (strcmp(name, "string-hash") == 0)
        return p_string_hash(a, n);
    if (strcmp(name, "string-index") == 0)
        return p_string_index(a, n);
    if (strcmp(name, "string-join") == 0)
        return p_string_join(a, n);
    if (strcmp(name, "string=?") == 0)
        return p_str_cmp(a, n, 0);
    if (strcmp(name, "string<?") == 0)
        return p_str_cmp(a, n, 1);
    if (strcmp(name, "string>?") == 0)
        return p_str_cmp(a, n, 2);
    if (strcmp(name, "string<=?") == 0)
        return p_str_cmp(a, n, 3);
    if (strcmp(name, "string>=?") == 0)
        return p_str_cmp(a, n, 4);
    if (strcmp(name, "string?") == 0)
        return p_bool(n > 0 && AURA_IS_STRING(a[0]));
    if (strcmp(name, "substring") == 0)
        return p_substring(a, n);
    if (strcmp(name, "make-vector") == 0) {
        int64_t got[64];
        int64_t len;
        int64_t i;
        int64_t fill = AURA_V_VOID;
        int64_t out = 0;
        if (n < 1 || !p_is_int(a[0]) || p_unbox(a[0]) < 0 || p_unbox(a[0]) > 64)
            return p_err("make-vector");
        len = p_unbox(a[0]);
        if (n > 1)
            fill = a[1];
        for (i = 0; i < len; ++i)
            got[i] = fill;
        if (aura_rt_vec_new(got, (uint32_t)len, &out) != 0)
            return p_bare();
        return out;
    }
    if (strcmp(name, "vector->list") == 0) {
        int64_t got[64];
        uint32_t len = 0;
        uint32_t i;
        if (n < 1 || aura_rt_vec_len(a[0], &len) != 0)
            return p_err("vector->list");
        for (i = 0; i < len && i < 64u; ++i) {
            got[i] = AURA_V_VOID;
            aura_rt_vec_ref(a[0], p_box((int64_t)i), &got[i]);
        }
        return p_reverse_n(got, len);
    }
    if (strcmp(name, "vector-copy") == 0) {
        int64_t got[64];
        uint32_t len = 0;
        int64_t start = 0;
        int64_t end;
        int64_t i;
        int64_t out = 0;
        uint32_t c = 0;
        if (n < 1 || aura_rt_vec_len(a[0], &len) != 0)
            return p_err("vector-copy");
        if (n > 1 && p_is_int(a[1]))
            start = p_unbox(a[1]);
        end = (int64_t)len;
        if (n > 2 && p_is_int(a[2]))
            end = p_unbox(a[2]);
        if (start < 0 || end < start || end > (int64_t)len)
            return p_err("vector-copy");
        for (i = start; i < end && c < 64u; ++i)
            aura_rt_vec_ref(a[0], p_box(i), &got[c++]);
        if (aura_rt_vec_new(got, c, &out) != 0)
            return p_bare();
        return out;
    }
    if (strcmp(name, "vector-fill!") == 0) {
        uint32_t len = 0;
        uint32_t i;
        if (n < 2 || aura_rt_vec_len(a[0], &len) != 0)
            return p_err("vector-fill!: not a vector");
        for (i = 0; i < len; ++i) {
            if (aura_rt_vec_set(a[0], p_box((int64_t)i), a[1]) != 0)
                return p_err("vector-fill!");
        }
        return a[0];
    }
    if (strcmp(name, "make-f64vector") == 0)
        return p_make_f64(a, n);
    if (strcmp(name, "f64vector-length") == 0) {
        double xs[F64_CAP];
        uint32_t fn = 0;
        if (n < 1 || !p_f64_load(a[0], xs, &fn))
            return p_err("f64vector-length: expected an f64vector");
        return p_box((int64_t)fn);
    }
    if (strcmp(name, "f64vector-ref") == 0) {
        double xs[F64_CAP];
        uint32_t fn = 0;
        int64_t i;
        if (n < 2 || !p_is_int(a[1]) || !p_f64_load(a[0], xs, &fn))
            return p_err("f64vector-ref");
        i = p_unbox(a[1]);
        if (i < 0 || (uint32_t)i >= fn)
            return p_err("f64vector-ref");
        return aura_rt_box_f64(xs[i]);
    }
    if (strcmp(name, "f64vector-set!") == 0) {
        double xs[F64_CAP];
        uint32_t fn = 0;
        double v = 0.0;
        int64_t i;
        if (n < 3 || !p_is_int(a[1]) || !p_as_num(a[2], &v) || !p_f64_load(a[0], xs, &fn))
            return p_err("f64vector-set!");
        i = p_unbox(a[1]);
        if (i < 0 || (uint32_t)i >= fn)
            return p_err("f64vector-set!");
        xs[i] = v;
        return p_f64_mut(a[0], xs, fn);
    }
    if (strcmp(name, "f64vector-sum") == 0) {
        double xs[F64_CAP];
        uint32_t fn = 0;
        uint32_t i;
        double s = 0.0;
        if (n < 1 || !p_f64_load(a[0], xs, &fn))
            return p_err("f64vector-sum");
        for (i = 0; i < fn; ++i)
            s += xs[i];
        return aura_rt_box_f64(s);
    }
    if (strcmp(name, "f64vector-dot") == 0) {
        double xs[F64_CAP];
        double ys[F64_CAP];
        uint32_t nx = 0;
        uint32_t ny = 0;
        uint32_t i;
        double s = 0.0;
        if (n < 2 || !p_f64_load(a[0], xs, &nx) || !p_f64_load(a[1], ys, &ny) || nx != ny)
            return p_err("f64vector-dot");
        for (i = 0; i < nx; ++i)
            s += xs[i] * ys[i];
        return aura_rt_box_f64(s);
    }
    if (strcmp(name, "f64vector-max-index") == 0) {
        double xs[F64_CAP];
        uint32_t fn = 0;
        uint32_t i;
        uint32_t best = 0;
        if (n < 1 || !p_f64_load(a[0], xs, &fn) || fn == 0)
            return p_err("f64vector-max-index");
        for (i = 1; i < fn; ++i) {
            if (xs[i] > xs[best])
                best = i;
        }
        return p_box((int64_t)best);
    }
    if (strcmp(name, "f64vector-sub!") == 0) {
        double d[F64_CAP];
        double x[F64_CAP];
        double y[F64_CAP];
        uint32_t nd = 0;
        uint32_t nx = 0;
        uint32_t ny = 0;
        uint32_t i;
        if (n < 3 || !p_f64_load(a[0], d, &nd) || !p_f64_load(a[1], x, &nx) ||
            !p_f64_load(a[2], y, &ny) || nd != nx || nd != ny)
            return p_err("f64vector-sub!: lengths differ");
        for (i = 0; i < nd; ++i)
            d[i] = x[i] - y[i];
        return p_f64_mut(a[0], d, nd);
    }
    if (strcmp(name, "f64vector-ewma!") == 0) {
        double d[F64_CAP];
        double x[F64_CAP];
        uint32_t nd = 0;
        uint32_t nx = 0;
        uint32_t i;
        double alpha = 0.0;
        if (n < 3 || !p_as_num(a[2], &alpha) || !p_f64_load(a[0], d, &nd) ||
            !p_f64_load(a[1], x, &nx) || nd != nx)
            return p_err("f64vector-ewma!: lengths differ");
        for (i = 0; i < nd; ++i)
            d[i] = d[i] + alpha * (x[i] - d[i]);
        return p_f64_mut(a[0], d, nd);
    }
    if (strcmp(name, "bytes-i32-ref") == 0) {
        size_t len = 0;
        const char* s;
        int32_t v = 0;
        int64_t off;
        if (n < 2 || !AURA_IS_STRING(a[0]) || !p_is_int(a[1]))
            return p_err("bytes-i32-ref: expected (string byte-offset)");
        s = p_bytes(a[0], &len);
        off = p_unbox(a[1]);
        if (s == 0 || off < 0 || (size_t)off + 4u > len)
            return p_err("bytes-i32-ref: offset out of range");
        memcpy(&v, s + off, 4);
        return p_box(v);
    }
    if (strcmp(name, "bytes->f64vector") == 0) {
        size_t len = 0;
        const char* s;
        if (n < 1 || !AURA_IS_STRING(a[0]))
            return p_err("bytes->f64vector: expected a byte string");
        s = p_bytes(a[0], &len);
        if (s == 0 || len % 8u != 0 || g_host.string_mut == 0)
            return p_err("bytes->f64vector: expected a byte string");
        return g_host.string_mut(s, len);
    }
    if (strcmp(name, "f32-bytes->f64vector") == 0) {
        size_t len = 0;
        const char* s;
        double xs[F64_CAP];
        uint32_t i;
        uint32_t c;
        if (n < 1 || !AURA_IS_STRING(a[0]))
            return p_err("f32-bytes->f64vector: expected a byte string");
        s = p_bytes(a[0], &len);
        if (s == 0 || len % 4u != 0 || len / 4u > F64_CAP)
            return p_err("f32-bytes->f64vector: expected a byte string");
        c = (uint32_t)(len / 4u);
        for (i = 0; i < c; ++i) {
            float f = 0.0f;
            memcpy(&f, s + (size_t)i * 4u, 4);
            xs[i] = (double)f;
        }
        return p_f64_store(xs, c);
    }
    if (strcmp(name, "hash-length") == 0) {
        uint32_t id = p_hash_id(n ? a[0] : 0);
        uint32_t len = 0;
        if (id == UINT32_MAX || aura_rt_hash_len(id, &len) != 0)
            return p_err("hash-length");
        return p_box((int64_t)len);
    }
    if (strcmp(name, "hash?") == 0)
        return p_bool(n > 0 && p_is_ty(a[0], 4u));
    if (strcmp(name, "hash-has-key?") == 0) {
        uint32_t id = n ? p_hash_id(a[0]) : UINT32_MAX;
        int64_t got = 0;
        if (n < 2 || id == UINT32_MAX)
            return AURA_V_FALSE;
        return p_bool(aura_rt_hash_ref(id, a[1], &got) == 0);
    }
    if (strcmp(name, "hash-keys") == 0)
        return p_hash_list(n ? a[0] : 0, 1);
    if (strcmp(name, "hash-values") == 0)
        return p_hash_list(n ? a[0] : 0, 0);
    if (strcmp(name, "hash->alist") == 0)
        return p_hash_alist(n ? a[0] : 0);
    if (strcmp(name, "hash-copy") == 0) {
        uint32_t id = n ? p_hash_id(a[0]) : UINT32_MAX;
        uint32_t nid;
        if (id == UINT32_MAX)
            return p_err("hash-copy");
        nid = aura_rt_hash_clone(id);
        if (nid == UINT32_MAX)
            return p_err("hash-copy");
        return (int64_t)(((uint64_t)nid << 6) | (4ull << 2) | 1ull);
    }
    if (strcmp(name, "immutable-hash") == 0)
        return p_imm_new(AURA_V_VOID);
    if (strcmp(name, "immutable-hash?") == 0)
        return p_bool(n > 0 && p_is_ty(a[0], IMM_TY));
    if (strcmp(name, "ihash-set") == 0)
        return p_ihash_set(a, n, 0);
    if (strcmp(name, "ihash-remove") == 0)
        return p_ihash_set(a, n, 1);
    if (strcmp(name, "ihash-ref") == 0) {
        int64_t spine = AURA_V_VOID;
        if (n < 2 || !p_imm_spine(a[0], &spine))
            return p_err("ihash-ref");
        while (p_is_pair(spine)) {
            int64_t cell = p_car(spine);
            if (p_is_pair(cell) && p_key_eq(p_car(cell), a[1]))
                return p_cdr(cell);
            spine = p_cdr(spine);
        }
        return AURA_V_VOID;
    }
    if (strcmp(name, "ihash-has-key?") == 0) {
        int64_t spine = AURA_V_VOID;
        if (n < 2 || !p_imm_spine(a[0], &spine))
            return AURA_V_FALSE;
        while (p_is_pair(spine)) {
            int64_t cell = p_car(spine);
            if (p_is_pair(cell) && p_key_eq(p_car(cell), a[1]))
                return AURA_V_TRUE;
            spine = p_cdr(spine);
        }
        return AURA_V_FALSE;
    }
    if (strcmp(name, "ihash-count") == 0) {
        int64_t spine = AURA_V_VOID;
        int64_t c = 0;
        if (n < 1 || !p_imm_spine(a[0], &spine))
            return p_err("ihash-count");
        while (p_is_pair(spine)) {
            c++;
            spine = p_cdr(spine);
        }
        return p_box(c);
    }
    if (strcmp(name, "ihash-keys") == 0) {
        int64_t spine = AURA_V_VOID;
        int64_t got[PRIM_CAP];
        uint32_t c = 0;
        if (n < 1 || !p_imm_spine(a[0], &spine))
            return p_err("ihash-keys");
        while (p_is_pair(spine) && c < PRIM_CAP) {
            int64_t cell = p_car(spine);
            if (p_is_pair(cell))
                got[c++] = p_car(cell);
            spine = p_cdr(spine);
        }
        return p_reverse_n(got, c);
    }
    if (strcmp(name, "boolean?") == 0)
        return p_bool(n > 0 && (a[0] == AURA_V_TRUE || a[0] == AURA_V_FALSE));
    if (strcmp(name, "void") == 0)
        return AURA_V_VOID;
    if (strcmp(name, "void?") == 0)
        return p_bool(n > 0 && p_is_nil(a[0]));
    if (strcmp(name, "procedure?") == 0)
        return p_bool(n > 0 && (p_is_ty(a[0], 1u) || p_is_ty(a[0], 5u)));
    if (strcmp(name, "symbol?") == 0)
        return p_bool(n > 0 && AURA_IS_SYMBOL(a[0]) && !p_keyword(a[0]));
    if (strcmp(name, "keyword?") == 0)
        return p_bool(n > 0 && p_keyword(a[0]));
    if (strcmp(name, "keyword->string") == 0) {
        size_t len = 0;
        const char* s;
        if (n < 1 || !p_keyword(a[0]))
            return AURA_V_VOID;
        s = p_bytes(a[0], &len);
        if (s == 0 || len < 1)
            return AURA_V_VOID;
        return p_str_new(s + 1, len - 1u);
    }
    if (strcmp(name, "symbol-append") == 0) {
        char buf[160];
        size_t used = 0;
        uint32_t i;
        buf[0] = 0;
        for (i = 0; i < n; ++i) {
            if (AURA_IS_STRING(a[i])) {
                size_t sl = 0;
                const char* s = p_bytes(a[i], &sl);
                if (s != 0) {
                    if (used + sl >= sizeof buf)
                        return p_err("symbol-append");
                    memcpy(buf + used, s, sl);
                    used += sl;
                }
            } else if (p_is_int(a[i])) {
                char tmp[32];
                int k = snprintf(tmp, sizeof tmp, "%lld", (long long)p_unbox(a[i]));
                if (k < 0 || used + (size_t)k >= sizeof buf)
                    return p_err("symbol-append");
                memcpy(buf + used, tmp, (size_t)k);
                used += (size_t)k;
            }
        }
        buf[used] = 0;
        return p_str_new(buf, used);
    }
    if (strcmp(name, "gensym") == 0) {
        char buf[160];
        uint64_t id = g_gs++;
        if (n > 0 && AURA_IS_STRING(a[0])) {
            size_t sl = 0;
            const char* s = p_bytes(a[0], &sl);
            if (s != 0 && sl > 0) {
                snprintf(buf, sizeof buf, "%.*s__%llu", (int)(sl > 80 ? 80 : sl), s,
                         (unsigned long long)id);
                return p_str_new(buf, strlen(buf));
            }
        }
        snprintf(buf, sizeof buf, "G__%llu", (unsigned long long)id);
        return p_str_new(buf, strlen(buf));
    }
    if (strcmp(name, "type?") == 0) {
        size_t len = 0;
        const char* s;
        const char* want;
        if (n < 2 || !AURA_IS_STRING(a[1]))
            return p_box(0);
        s = p_bytes(a[1], &len);
        want = p_type_name(a[0]);
        if (s == 0)
            return p_box(0);
        return p_box(strcmp(s, want) == 0 ? 1 : 0);
    }
    if (strcmp(name, "datum->string") == 0) {
        char buf[160];
        size_t used = 0;
        if (n < 1)
            return p_err("datum->string");
        buf[0] = 0;
        p_dat(buf, sizeof buf - 1u, &used, a[0], 16);
        return p_str_new(buf, used);
    }
    if (strcmp(name, "number->string") == 0) {
        char buf[80];
        int radix = 10;
        if (n < 1)
            return p_box(0);
        if (n > 1) {
            if (!p_is_int(a[1]) || p_unbox(a[1]) < 2 || p_unbox(a[1]) > 36)
                return p_err("number->string");
            radix = (int)p_unbox(a[1]);
        }
        if (AURA_IS_FLOAT(a[0])) {
            if (radix != 10)
                return p_err("number->string");
            aura_rt_format_float(buf, sizeof buf, aura_rt_float_of(a[0]));
            return p_str_new(buf, strlen(buf));
        }
        if (!p_is_int(a[0]))
            return p_str_new("0", 1);
        if (radix == 10) {
            snprintf(buf, sizeof buf, "%lld", (long long)p_unbox(a[0]));
            return p_str_new(buf, strlen(buf));
        }
        {
            static const char* digs = "0123456789abcdefghijklmnopqrstuvwxyz";
            char tmp[80];
            int sp = 0;
            int64_t v = p_unbox(a[0]);
            int neg = v < 0;
            uint64_t u = neg ? (uint64_t)(-v) : (uint64_t)v;
            if (v == 0)
                return p_str_new("0", 1);
            while (u > 0 && sp < 70) {
                tmp[sp++] = digs[u % (uint64_t)radix];
                u /= (uint64_t)radix;
            }
            {
                int j = 0;
                if (neg)
                    buf[j++] = '-';
                while (sp > 0)
                    buf[j++] = tmp[--sp];
                buf[j] = 0;
            }
        }
        return p_str_new(buf, strlen(buf));
    }
    if (strcmp(name, "string->number") == 0) {
        size_t len = 0;
        const char* s;
        int radix = 10;
        int saw_dot = 0;
        size_t i;
        if (n < 1 || !AURA_IS_STRING(a[0]))
            return AURA_V_FALSE;
        if (n > 1) {
            if (!p_is_int(a[1]) || p_unbox(a[1]) < 2 || p_unbox(a[1]) > 36)
                return p_err("string->number");
            radix = (int)p_unbox(a[1]);
        }
        s = p_bytes(a[0], &len);
        if (s == 0 || len == 0)
            return AURA_V_FALSE;
        for (i = 0; i < len; ++i) {
            if (s[i] == '.' || s[i] == 'e' || s[i] == 'E')
                saw_dot = 1;
        }
        if (saw_dot && radix == 10) {
            char tmp[80];
            double d = 0.0;
            if (len >= sizeof tmp)
                return AURA_V_FALSE;
            memcpy(tmp, s, len);
            tmp[len] = 0;
            if (sscanf(tmp, "%lf", &d) != 1)
                return AURA_V_FALSE;
            return aura_rt_box_f64(d);
        }
        {
            int64_t sign = 1;
            int64_t acc = 0;
            size_t k = 0;
            if (s[0] == '+' || s[0] == '-') {
                if (s[0] == '-')
                    sign = -1;
                k = 1;
            }
            if (k >= len)
                return AURA_V_FALSE;
            for (; k < len; ++k) {
                int dig;
                char c = s[k];
                if (c >= '0' && c <= '9')
                    dig = c - '0';
                else if (c >= 'a' && c <= 'z')
                    dig = 10 + c - 'a';
                else if (c >= 'A' && c <= 'Z')
                    dig = 10 + c - 'A';
                else
                    return AURA_V_FALSE;
                if (dig >= radix)
                    return AURA_V_FALSE;
                acc = acc * radix + dig;
            }
            return p_box(acc * sign);
        }
    }
    (void)a;
    (void)n;
    return p_void();
}

static int p_known_name(const char* name) {
    static const char* names[] = {"abs",
                                  "acos",
                                  "asin",
                                  "atan",
                                  "ceil",
                                  "ceiling",
                                  "cos",
                                  "sin",
                                  "tan",
                                  "exp",
                                  "log",
                                  "log10",
                                  "sqrt",
                                  "floor",
                                  "trunc",
                                  "truncate",
                                  "round",
                                  "pow",
                                  "exact",
                                  "inexact->exact",
                                  "inexact",
                                  "exact->inexact",
                                  "exact?",
                                  "inexact?",
                                  "float?",
                                  "integer?",
                                  "number?",
                                  "modulo",
                                  "mod",
                                  "gcd",
                                  "lcm",
                                  "max",
                                  "min",
                                  "equal?",
                                  "append",
                                  "assv",
                                  "member",
                                  "memv",
                                  "caaar",
                                  "caadr",
                                  "caar",
                                  "cadar",
                                  "caddr",
                                  "cadr",
                                  "cdaar",
                                  "cdadr",
                                  "cdar",
                                  "cddar",
                                  "cdddr",
                                  "cddr",
                                  "filter",
                                  "foldl",
                                  "for-each",
                                  "map",
                                  "list->string",
                                  "list->vector",
                                  "list-ref",
                                  "list-sort",
                                  "list?",
                                  "reverse",
                                  "set-car!",
                                  "set-cdr!",
                                  "take",
                                  "drop",
                                  "apply",
                                  "char?",
                                  "char=?",
                                  "char<?",
                                  "char->integer",
                                  "integer->char",
                                  "char-alphabetic?",
                                  "char-numeric?",
                                  "char-whitespace?",
                                  "char-upcase",
                                  "char-downcase",
                                  "char-ready?",
                                  "string->list",
                                  "string-append",
                                  "string-byte-length",
                                  "string-copy",
                                  "string-fill!",
                                  "string-hash",
                                  "string-index",
                                  "string-join",
                                  "string=?",
                                  "string<?",
                                  "string>?",
                                  "string<=?",
                                  "string>=?",
                                  "string?",
                                  "substring",
                                  "make-vector",
                                  "vector->list",
                                  "vector-copy",
                                  "vector-fill!",
                                  "make-f64vector",
                                  "f64vector-length",
                                  "f64vector-ref",
                                  "f64vector-set!",
                                  "f64vector-sum",
                                  "f64vector-dot",
                                  "f64vector-max-index",
                                  "f64vector-sub!",
                                  "f64vector-ewma!",
                                  "bytes-i32-ref",
                                  "bytes->f64vector",
                                  "f32-bytes->f64vector",
                                  "hash-length",
                                  "hash?",
                                  "hash-has-key?",
                                  "hash-keys",
                                  "hash-values",
                                  "hash->alist",
                                  "hash-copy",
                                  "immutable-hash",
                                  "immutable-hash?",
                                  "ihash-set",
                                  "ihash-remove",
                                  "ihash-ref",
                                  "ihash-has-key?",
                                  "ihash-count",
                                  "ihash-keys",
                                  "boolean?",
                                  "void",
                                  "void?",
                                  "procedure?",
                                  "symbol?",
                                  "keyword?",
                                  "keyword->string",
                                  "symbol-append",
                                  "gensym",
                                  "type?",
                                  "datum->string",
                                  "number->string",
                                  "string->number",
                                  /* Issue #5690 */
                                  "current-time",
                                  "current-time-ms",
                                  "monotonic-ms",
                                  /* Issue #5682 */
                                  "bitwise-and",
                                  "bitwise-ior",
                                  "bitwise-xor",
                                  "bitwise-not",
                                  "bit-count",
                                  "integer-length",
                                  "arithmetic-shift",
                                  "string-upcase",
                                  "string-downcase",
                                  "string-fnv1-32",
                                  "string-split-words",
                                  "caaaar",
                                  "caaadr",
                                  "caadar",
                                  "caaddr",
                                  "cadaar",
                                  "cadadr",
                                  "caddar",
                                  "cadddr",
                                  "cdaaar",
                                  "cdaadr",
                                  "cdadar",
                                  "cdaddr",
                                  "cddaar",
                                  "cddadr",
                                  "cdddar",
                                  "cddddr"};
    uint32_t i;
    if (name == 0)
        return 0;
    for (i = 0; i < sizeof names / sizeof names[0]; ++i) {
        if (strcmp(names[i], name) == 0)
            return 1;
    }
    return 0;
}

int aura_rt_prim_known(const char* name) {
    return p_known_name(name);
}

int64_t aura_rt_prim_apply(const char* name, int64_t* args, uint32_t argc) {
    if (!p_known_name(name))
        return p_void();
    return p_dispatch(name, args, argc);
}
