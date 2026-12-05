/* lib/rt/ffi.c — Native C FFI runtime for --emit-c / --emit-binary (#5719).
 *
 * Implements the std/ffi surface in C17 for standalone AOT images:
 *   c-load, c-func, c-alloc, c-free, c-opaque, c-opaque?, c-opaque->int,
 *   c-struct-size, c-struct-set!, c-struct-ref,
 *   c-view, c-view?, c-view-length, c-view-ref, c-view-set!,
 *   c-handle, c-close!, c-handle-live?, c-handle-tag.
 *
 * Uses POSIX dlopen/dlsym and matches the host evaluator's signature grammar
 * and SysV/AAPCS64 by-class register marshaling (up to 16 integer-class and
 * 8 Float arguments). Strict C17 -pedantic clean via memcpy symbol-to-fnptr
 * conversion. */
#define _GNU_SOURCE

#include "aura_rt.h"
#include "ext_loader.h"

#include <ctype.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    FFI_MAX_INT = 16,
    FFI_MAX_SSE = 8,
    FFI_MAX_ARGS = FFI_MAX_INT + FFI_MAX_SSE,
    FFI_TY_VOID = 0,
    FFI_TY_INT = 1,
    FFI_TY_FLOAT = 2,
    FFI_TY_STRING = 3,
    FFI_TY_OPAQUE = 4,
    FFI_TY_HANDLE = 5,
    VIEW_F64 = 0,
    VIEW_I64 = 1,
    VIEW_U64 = 2,
    VIEW_I32 = 3,
    VIEW_U32 = 4,
    VIEW_U8 = 5
};

static AuraRtPrimHost g_host;

static void ffi_install_ext_host(void);

void aura_rt_ffi_set_host(const AuraRtPrimHost* host) {
    if (host != 0)
        g_host = *host;
    else
        memset(&g_host, 0, sizeof g_host);
    ffi_install_ext_host();
}

static int64_t f_ref(unsigned ty, uint64_t idx) {
    return (int64_t)((idx << 6) | (((uint64_t)(ty & 15u)) << 2) | 1u);
}

static int f_is_ty(int64_t v, unsigned ty) {
    return (v & 3) == 1 && ((((uint64_t)v) >> 2) & 15u) == ty;
}

static uint64_t f_ref_idx(int64_t v) {
    return ((uint64_t)v) >> 6;
}

static int64_t f_box_i64(int64_t n) {
    if (n > AURA_FIXNUM_MAX || n < AURA_FIXNUM_MIN)
        return aura_rt_box_f64((double)n);
    return (int64_t)((uint64_t)n << 1);
}

static int64_t f_err(const char* msg) {
    if (g_host.type_error != 0)
        return g_host.type_error(msg != 0 ? msg : "ffi error");
    return AURA_V_VOID;
}

static const char* f_str(int64_t v, size_t* out_len) {
    if (!AURA_IS_STRING(v) || g_host.bytes == 0)
        return 0;
    return g_host.bytes(v, out_len);
}

static char* f_strdup_n(const char* s, size_t n) {
    char* p = (char*)malloc(n + 1);
    if (!p)
        return 0;
    if (n > 0)
        memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

/* ── Tables: libraries, functions, opaques/handles, views ───────── */

typedef struct FfiFunc {
    void* sym;
    char* name;
    int ret_type;
    uint32_t nargs;
    int arg_types[FFI_MAX_ARGS];
    char* handle_tags[FFI_MAX_ARGS];
    int convention; /* 0 = unboxed c-func, 1 = aura_ext tagged words */
} FfiFunc;

typedef struct FfiOpaque {
    void* ptr;
    size_t size;
    uint32_t gen;
    int live;
    int owned_malloc;
    int is_handle;
    void* finalizer_sym;
    char* tag;
} FfiOpaque;

typedef struct FfiView {
    uint32_t owner_slot;
    uint32_t owner_gen;
    size_t offset;
    size_t count;
    int kind;
} FfiView;

static void** g_libs;
static uint32_t g_lib_n;
static uint32_t g_lib_cap;

static FfiFunc* g_funcs;
static uint32_t g_func_n;
static uint32_t g_func_cap;

static FfiOpaque* g_opaques;
static uint32_t g_opaque_n;
static uint32_t g_opaque_cap;

static FfiView* g_views;
static uint32_t g_view_n;
static uint32_t g_view_cap;

void aura_rt_ffi_reset(void) {
    uint32_t i;
    uint32_t j;
    for (i = 0; i < g_func_n; ++i) {
        free(g_funcs[i].name);
        for (j = 0; j < g_funcs[i].nargs; ++j)
            free(g_funcs[i].handle_tags[j]);
    }
    free(g_funcs);
    g_funcs = 0;
    g_func_n = 0;
    g_func_cap = 0;

    for (i = 0; i < g_opaque_n; ++i)
        free(g_opaques[i].tag);
    free(g_opaques);
    g_opaques = 0;
    g_opaque_n = 0;
    g_opaque_cap = 0;

    free(g_views);
    g_views = 0;
    g_view_n = 0;
    g_view_cap = 0;

    free(g_libs);
    g_libs = 0;
    g_lib_n = 0;
    g_lib_cap = 0;
    memset(&g_host, 0, sizeof g_host);
}

static uint64_t opaque_pack(uint32_t slot, uint32_t gen) {
    /* Ref payload is 58 bits (bits 6..63). Pack gen in upper 26 bits and slot in lower 32 bits. */
    return (((uint64_t)(gen & 0x03FFFFFFu)) << 32) | (uint64_t)slot;
}

static uint32_t opaque_slot_of(int64_t v) {
    return (uint32_t)(f_ref_idx(v) & 0xFFFFFFFFu);
}

static uint32_t opaque_gen_of(int64_t v) {
    return (uint32_t)((f_ref_idx(v) >> 32) & 0x03FFFFFFu);
}

static int64_t opaque_alloc_slot(void* ptr, size_t size, int owned_malloc, int is_handle,
                                 void* finalizer_sym, const char* tag, size_t tag_len) {
    uint32_t i;
    uint32_t slot = UINT32_MAX;
    if (!owned_malloc && !is_handle && ptr != 0) {
        for (i = 0; i < g_opaque_n; ++i) {
            if (g_opaques[i].live && !g_opaques[i].owned_malloc && !g_opaques[i].is_handle &&
                g_opaques[i].ptr == ptr) {
                return f_ref(AURA_RT_TY_OPAQUE, opaque_pack(i, g_opaques[i].gen));
            }
        }
    }
    for (i = 0; i < g_opaque_n; ++i) {
        if (!g_opaques[i].live) {
            slot = i;
            break;
        }
    }
    if (slot == UINT32_MAX) {
        if (g_opaque_n == g_opaque_cap) {
            uint32_t ncap = g_opaque_cap == 0 ? 32u : g_opaque_cap * 2u;
            FfiOpaque* grown = (FfiOpaque*)realloc(g_opaques, (size_t)ncap * sizeof *grown);
            if (!grown)
                return f_err("c-opaque: out of memory");
            g_opaques = grown;
            g_opaque_cap = ncap;
        }
        slot = g_opaque_n++;
        g_opaques[slot].gen = 0;
        g_opaques[slot].tag = 0;
    }
    g_opaques[slot].gen = (g_opaques[slot].gen + 1u) & 0x03FFFFFFu;
    if (g_opaques[slot].gen == 0)
        g_opaques[slot].gen = 1u;
    free(g_opaques[slot].tag);
    g_opaques[slot].ptr = ptr;
    g_opaques[slot].size = size;
    g_opaques[slot].live = 1;
    g_opaques[slot].owned_malloc = owned_malloc;
    g_opaques[slot].is_handle = is_handle;
    g_opaques[slot].finalizer_sym = finalizer_sym;
    g_opaques[slot].tag = (tag && tag_len > 0) ? f_strdup_n(tag, tag_len) : 0;
    return f_ref(AURA_RT_TY_OPAQUE, opaque_pack(slot, g_opaques[slot].gen));
}

static FfiOpaque* opaque_resolve(int64_t v, int* stale_out) {
    uint32_t slot;
    uint32_t gen;
    if (stale_out)
        *stale_out = 0;
    if (!f_is_ty(v, AURA_RT_TY_OPAQUE))
        return 0;
    slot = opaque_slot_of(v);
    gen = opaque_gen_of(v);
    if (slot >= g_opaque_n)
        return 0;
    if (!g_opaques[slot].live || g_opaques[slot].gen != gen) {
        if (stale_out)
            *stale_out = 1;
        return 0;
    }
    return &g_opaques[slot];
}

/* ── Signature parser ───────────────────────────────────────────── */

static int parse_type_token(const char* s, size_t n, char** tag_out) {
    if (tag_out)
        *tag_out = 0;
    while (n > 0 && isspace((unsigned char)*s)) {
        ++s;
        --n;
    }
    while (n > 0 && isspace((unsigned char)s[n - 1]))
        --n;
    if (n == 0)
        return -1;
    if ((n == 4 && strncmp(s, "Void", 4) == 0) || (n == 4 && strncmp(s, "void", 4) == 0))
        return FFI_TY_VOID;
    if ((n == 3 && strncmp(s, "Int", 3) == 0) || (n == 3 && strncmp(s, "int", 3) == 0) ||
        (n == 3 && strncmp(s, "i64", 3) == 0))
        return FFI_TY_INT;
    if ((n == 5 && strncmp(s, "Float", 5) == 0) || (n == 5 && strncmp(s, "float", 5) == 0) ||
        (n == 6 && strncmp(s, "double", 6) == 0) || (n == 3 && strncmp(s, "f64", 3) == 0))
        return FFI_TY_FLOAT;
    if ((n == 6 && strncmp(s, "String", 6) == 0) || (n == 6 && strncmp(s, "string", 6) == 0))
        return FFI_TY_STRING;
    if ((n == 6 && strncmp(s, "Opaque", 6) == 0) || (n == 6 && strncmp(s, "opaque", 6) == 0) ||
        (n == 3 && strncmp(s, "ptr", 3) == 0) || (n == 7 && strncmp(s, "Pointer", 7) == 0))
        return FFI_TY_OPAQUE;
    if (n > 7 && strncmp(s, "Handle:", 7) == 0) {
        if (tag_out)
            *tag_out = f_strdup_n(s + 7, n - 7);
        return FFI_TY_HANDLE;
    }
    return -1;
}

static int parse_ffi_sig(const char* sig, size_t sig_len, int* ret_out, int* args_out,
                         char** tags_out, uint32_t* nargs_out) {
    const char* lp;
    const char* rp;
    const char* arrow;
    const char* p;
    uint32_t n = 0;
    int rt;
    lp = (const char*)memchr(sig, '(', sig_len);
    if (!lp)
        return 0;
    rp = (const char*)memchr(lp + 1, ')', (size_t)((sig + sig_len) - (lp + 1)));
    if (!rp)
        return 0;
    arrow = 0;
    for (p = rp + 1; p + 1 < sig + sig_len; ++p) {
        if (p[0] == '-' && p[1] == '>') {
            arrow = p;
            break;
        }
    }
    if (!arrow)
        return 0;
    rt = parse_type_token(arrow + 2, (size_t)((sig + sig_len) - (arrow + 2)), 0);
    if (rt < 0 || rt == FFI_TY_HANDLE)
        return 0;

    p = lp + 1;
    while (p < rp) {
        const char* start;
        size_t len;
        int ty;
        char* tag = 0;
        while (p < rp && (isspace((unsigned char)*p) || *p == ','))
            ++p;
        if (p >= rp)
            break;
        start = p;
        while (p < rp && !isspace((unsigned char)*p) && *p != ',')
            ++p;
        len = (size_t)(p - start);
        if (n >= FFI_MAX_ARGS)
            goto fail;
        ty = parse_type_token(start, len, &tag);
        if (ty < 0) {
            free(tag);
            goto fail;
        }
        args_out[n] = ty;
        tags_out[n] = tag;
        ++n;
    }
    if (n == 1 && args_out[0] == FFI_TY_VOID) {
        free(tags_out[0]);
        tags_out[0] = 0;
        n = 0;
    }
    {
        uint32_t i;
        uint32_t ni = 0;
        uint32_t nd = 0;
        for (i = 0; i < n; ++i) {
            if (args_out[i] == FFI_TY_VOID)
                goto fail;
            if (args_out[i] == FFI_TY_FLOAT)
                ++nd;
            else
                ++ni;
        }
        if (ni > FFI_MAX_INT || nd > FFI_MAX_SSE)
            goto fail;
    }
    *ret_out = rt;
    *nargs_out = n;
    return 1;

fail:
    while (n > 0) {
        --n;
        free(tags_out[n]);
        tags_out[n] = 0;
    }
    return 0;
}

/* ── Raw C ABI call marshaling (strict ISO C17 via memcpy) ──────── */

#define FFI_INVOKE_RET_I64(params, call_expr)                                                      \
    do {                                                                                           \
        int64_t(*_f) params;                                                                       \
        memcpy(&_f, &sym, sizeof _f);                                                              \
        return (int64_t)(call_expr);                                                               \
    } while (0)

#define FFI_INVOKE_RET_F64(params, call_expr)                                                      \
    do {                                                                                           \
        double(*_f) params;                                                                        \
        memcpy(&_f, &sym, sizeof _f);                                                              \
        return (double)(call_expr);                                                                \
    } while (0)

static int64_t call_i64_by_class(void* sym, const int64_t* ic, int ni, const double* dc, int nd) {
    if (nd == 0) {
        switch (ni) {
            case 0:
                FFI_INVOKE_RET_I64((void), _f());
            case 1:
                FFI_INVOKE_RET_I64((int64_t), _f(ic[0]));
            case 2:
                FFI_INVOKE_RET_I64((int64_t, int64_t), _f(ic[0], ic[1]));
            case 3:
                FFI_INVOKE_RET_I64((int64_t, int64_t, int64_t), _f(ic[0], ic[1], ic[2]));
            case 4:
                FFI_INVOKE_RET_I64((int64_t, int64_t, int64_t, int64_t),
                                   _f(ic[0], ic[1], ic[2], ic[3]));
            case 5:
                FFI_INVOKE_RET_I64((int64_t, int64_t, int64_t, int64_t, int64_t),
                                   _f(ic[0], ic[1], ic[2], ic[3], ic[4]));
            case 6:
                FFI_INVOKE_RET_I64((int64_t, int64_t, int64_t, int64_t, int64_t, int64_t),
                                   _f(ic[0], ic[1], ic[2], ic[3], ic[4], ic[5]));
            default:
                FFI_INVOKE_RET_I64((int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t,
                                    int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t,
                                    int64_t, int64_t),
                                   _f(ic[0], ic[1], ic[2], ic[3], ic[4], ic[5], ic[6], ic[7], ic[8],
                                      ic[9], ic[10], ic[11], ic[12], ic[13], ic[14], ic[15]));
        }
    }
    if (ni == 0) {
        switch (nd) {
            case 1:
                FFI_INVOKE_RET_I64((double), _f(dc[0]));
            case 2:
                FFI_INVOKE_RET_I64((double, double), _f(dc[0], dc[1]));
            case 3:
                FFI_INVOKE_RET_I64((double, double, double), _f(dc[0], dc[1], dc[2]));
            case 4:
                FFI_INVOKE_RET_I64((double, double, double, double),
                                   _f(dc[0], dc[1], dc[2], dc[3]));
            default:
                FFI_INVOKE_RET_I64((double, double, double, double, double, double, double, double),
                                   _f(dc[0], dc[1], dc[2], dc[3], dc[4], dc[5], dc[6], dc[7]));
        }
    }
    /* Mixed int + float: int regs and FP regs are orthogonal on SysV x86_64 and AAPCS64. */
    FFI_INVOKE_RET_I64((int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t,
                        int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t,
                        double, double, double, double, double, double, double, double),
                       _f(ic[0], ic[1], ic[2], ic[3], ic[4], ic[5], ic[6], ic[7], ic[8], ic[9],
                          ic[10], ic[11], ic[12], ic[13], ic[14], ic[15], dc[0], dc[1], dc[2],
                          dc[3], dc[4], dc[5], dc[6], dc[7]));
}

static double call_f64_by_class(void* sym, const int64_t* ic, int ni, const double* dc, int nd) {
    if (ni == 0) {
        switch (nd) {
            case 0:
                FFI_INVOKE_RET_F64((void), _f());
            case 1:
                FFI_INVOKE_RET_F64((double), _f(dc[0]));
            case 2:
                FFI_INVOKE_RET_F64((double, double), _f(dc[0], dc[1]));
            case 3:
                FFI_INVOKE_RET_F64((double, double, double), _f(dc[0], dc[1], dc[2]));
            case 4:
                FFI_INVOKE_RET_F64((double, double, double, double),
                                   _f(dc[0], dc[1], dc[2], dc[3]));
            default:
                FFI_INVOKE_RET_F64((double, double, double, double, double, double, double, double),
                                   _f(dc[0], dc[1], dc[2], dc[3], dc[4], dc[5], dc[6], dc[7]));
        }
    }
    if (nd == 0) {
        switch (ni) {
            case 1:
                FFI_INVOKE_RET_F64((int64_t), _f(ic[0]));
            case 2:
                FFI_INVOKE_RET_F64((int64_t, int64_t), _f(ic[0], ic[1]));
            case 3:
                FFI_INVOKE_RET_F64((int64_t, int64_t, int64_t), _f(ic[0], ic[1], ic[2]));
            default:
                FFI_INVOKE_RET_F64((int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t,
                                    int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t,
                                    int64_t, int64_t),
                                   _f(ic[0], ic[1], ic[2], ic[3], ic[4], ic[5], ic[6], ic[7], ic[8],
                                      ic[9], ic[10], ic[11], ic[12], ic[13], ic[14], ic[15]));
        }
    }
    FFI_INVOKE_RET_F64((int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t,
                        int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t,
                        double, double, double, double, double, double, double, double),
                       _f(ic[0], ic[1], ic[2], ic[3], ic[4], ic[5], ic[6], ic[7], ic[8], ic[9],
                          ic[10], ic[11], ic[12], ic[13], ic[14], ic[15], dc[0], dc[1], dc[2],
                          dc[3], dc[4], dc[5], dc[6], dc[7]));
}

static void run_finalizer_sym(void* sym, void* ptr) {
    void (*fn)(void*);
    if (!sym)
        return;
    memcpy(&fn, &sym, sizeof fn);
    fn(ptr);
}

/* ── Public predicates & callable dispatch ──────────────────────── */

int aura_rt_ffi_is_fn(int64_t val) {
    return f_is_ty(val, AURA_RT_TY_FFI_FN);
}

int aura_rt_ffi_is_opaque(int64_t val) {
    return f_is_ty(val, AURA_RT_TY_OPAQUE);
}

int aura_rt_ffi_is_view(int64_t val) {
    return f_is_ty(val, AURA_RT_TY_VIEW);
}

int64_t aura_rt_ffi_call(int64_t callee, int64_t* args, uint32_t argc) {
    uint64_t fidx;
    const FfiFunc* fn;
    int64_t ic[FFI_MAX_INT];
    double dc[FFI_MAX_SSE];
    int ni = 0;
    int nd = 0;
    uint32_t i;
    char msg[256];

    if (!f_is_ty(callee, AURA_RT_TY_FFI_FN))
        return f_err("c-func: not a callable FFI function");
    fidx = f_ref_idx(callee);
    if (fidx >= g_func_n)
        return f_err("c-func: invalid function id");
    fn = &g_funcs[fidx];
    if (argc != fn->nargs) {
        snprintf(msg, sizeof msg, "c-func %s: expected %u argument%s, got %u",
                 fn->name ? fn->name : "?", fn->nargs, fn->nargs == 1 ? "" : "s", argc);
        return f_err(msg);
    }
    if (fn->convention == 1) {
        aura_v (*tagged)(const aura_v*, size_t);
        int64_t dummy = 0;
        const int64_t* argv = args != 0 ? args : &dummy;
        memcpy(&tagged, &fn->sym, sizeof tagged);
        return tagged(argv, (size_t)argc);
    }
    memset(ic, 0, sizeof ic);
    memset(dc, 0, sizeof dc);
    for (i = 0; i < argc; ++i) {
        int at = fn->arg_types[i];
        int64_t a = args[i];
        if (at == FFI_TY_FLOAT) {
            if (AURA_IS_FLOAT(a))
                dc[nd++] = aura_rt_float_of(a);
            else if (AURA_IS_FIXNUM(a))
                dc[nd++] = (double)aura_rt_unbox_fixnum(a);
            else {
                snprintf(msg, sizeof msg, "c-func %s: argument %u: expected Float",
                         fn->name ? fn->name : "?", i + 1);
                return f_err(msg);
            }
        } else if (at == FFI_TY_INT) {
            if (!AURA_IS_FIXNUM(a)) {
                snprintf(msg, sizeof msg, "c-func %s: argument %u: expected Int",
                         fn->name ? fn->name : "?", i + 1);
                return f_err(msg);
            }
            ic[ni++] = aura_rt_unbox_fixnum(a);
        } else if (at == FFI_TY_STRING) {
            size_t slen = 0;
            const char* bytes = f_str(a, &slen);
            (void)slen;
            if (!bytes) {
                snprintf(msg, sizeof msg, "c-func %s: argument %u: expected String",
                         fn->name ? fn->name : "?", i + 1);
                return f_err(msg);
            }
            ic[ni++] = (int64_t)(uintptr_t)bytes;
        } else if (at == FFI_TY_OPAQUE) {
            if (AURA_IS_FIXNUM(a)) {
                ic[ni++] = aura_rt_unbox_fixnum(a);
            } else if (f_is_ty(a, AURA_RT_TY_OPAQUE)) {
                int stale = 0;
                FfiOpaque* op = opaque_resolve(a, &stale);
                if (!op) {
                    snprintf(msg, sizeof msg,
                             stale ? "c-func %s: argument %u: stale opaque (the slot was recycled)"
                                   : "c-func %s: argument %u: expected Opaque",
                             fn->name ? fn->name : "?", i + 1);
                    return f_err(msg);
                }
                ic[ni++] = (int64_t)(uintptr_t)op->ptr;
            } else {
                snprintf(msg, sizeof msg, "c-func %s: argument %u: expected Opaque",
                         fn->name ? fn->name : "?", i + 1);
                return f_err(msg);
            }
        } else if (at == FFI_TY_HANDLE) {
            int stale = 0;
            FfiOpaque* op = opaque_resolve(a, &stale);
            const char* want_tag = fn->handle_tags[i];
            if (!op || !op->is_handle || !op->tag || !want_tag || strcmp(op->tag, want_tag) != 0) {
                snprintf(msg, sizeof msg,
                         stale ? "c-func %s: argument %u: stale opaque (the slot was recycled)"
                               : "c-func %s: argument %u: This argument must be an `%s` handle",
                         fn->name ? fn->name : "?", i + 1, want_tag ? want_tag : "");
                return f_err(msg);
            }
            ic[ni++] = (int64_t)(uintptr_t)op->ptr;
        }
    }

    switch (fn->ret_type) {
        case FFI_TY_VOID:
            (void)call_i64_by_class(fn->sym, ic, ni, dc, nd);
            return AURA_V_VOID;
        case FFI_TY_FLOAT: {
            double rv = call_f64_by_class(fn->sym, ic, ni, dc, nd);
            return aura_rt_box_f64(rv);
        }
        case FFI_TY_STRING: {
            int64_t raw = call_i64_by_class(fn->sym, ic, ni, dc, nd);
            const char* s = (const char*)(uintptr_t)raw;
            if (!s || g_host.string == 0)
                return AURA_V_VOID;
            return g_host.string(s, strlen(s));
        }
        case FFI_TY_OPAQUE: {
            int64_t raw = call_i64_by_class(fn->sym, ic, ni, dc, nd);
            return opaque_alloc_slot((void*)(uintptr_t)raw, 0, 0, 0, 0, 0, 0);
        }
        default: {
            int64_t rv = call_i64_by_class(fn->sym, ic, ni, dc, nd);
            return f_box_i64(rv);
        }
    }
}

/* ── Primitive implementations ──────────────────────────────────── */

static int view_elem_size(int kind) {
    switch (kind) {
        case VIEW_F64:
        case VIEW_I64:
        case VIEW_U64:
            return 8;
        case VIEW_I32:
        case VIEW_U32:
            return 4;
        case VIEW_U8:
            return 1;
        default:
            return 0;
    }
}

static int parse_view_kind(int64_t v) {
    size_t len = 0;
    const char* s = 0;
    if (AURA_IS_STRING(v))
        s = f_str(v, &len);
    else if (AURA_IS_SYMBOL(v)) {
        s = aura_rt_lit_at((uint64_t)AURA_SYMBOL_IDX(v));
        len = s ? strlen(s) : 0;
    }
    if (!s)
        return -1;
    if (len == 3 && strncmp(s, "f64", 3) == 0)
        return VIEW_F64;
    if (len == 3 && strncmp(s, "i64", 3) == 0)
        return VIEW_I64;
    if (len == 3 && strncmp(s, "u64", 3) == 0)
        return VIEW_U64;
    if (len == 3 && strncmp(s, "i32", 3) == 0)
        return VIEW_I32;
    if (len == 3 && strncmp(s, "u32", 3) == 0)
        return VIEW_U32;
    if (len == 2 && strncmp(s, "u8", 2) == 0)
        return VIEW_U8;
    return -1;
}

static int64_t prim_c_load(int64_t* args, uint32_t argc) {
    size_t len = 0;
    const char* path;
    char* path_z;
    void* lib;
    uint32_t idx;
    if (argc < 1)
        return f_box_i64(0);
    path = f_str(args[0], &len);
    if (!path)
        return f_box_i64(0);
    path_z = f_strdup_n(path, len);
    if (!path_z)
        return f_box_i64(0);
    lib = dlopen(path_z, RTLD_NOW | RTLD_LOCAL);
    free(path_z);
    if (!lib) {
        const char* err = dlerror();
        fprintf(stderr, "c-load: %s\n", err ? err : "dlopen failed");
        return f_box_i64(0);
    }
    if (g_lib_n == g_lib_cap) {
        uint32_t ncap = g_lib_cap == 0 ? 16u : g_lib_cap * 2u;
        void** grown = (void**)realloc(g_libs, (size_t)ncap * sizeof *grown);
        if (!grown)
            return f_box_i64(0);
        g_libs = grown;
        g_lib_cap = ncap;
    }
    idx = g_lib_n++;
    g_libs[idx] = lib;
    return f_box_i64((int64_t)idx);
}

static int64_t prim_c_func(int64_t* args, uint32_t argc) {
    int64_t raw_id;
    void* lib = RTLD_DEFAULT;
    size_t name_len = 0;
    size_t sig_len = 0;
    const char* name_s;
    const char* sig_s;
    char* name_z;
    void* sym;
    int ret_type = FFI_TY_INT;
    int arg_types[FFI_MAX_ARGS];
    char* handle_tags[FFI_MAX_ARGS];
    uint32_t nargs = 0;
    uint32_t fidx;

    if (argc < 3 || !AURA_IS_FIXNUM(args[0]))
        return f_box_i64(0);
    raw_id = aura_rt_unbox_fixnum(args[0]);
    if (raw_id >= 0) {
        if ((uint64_t)raw_id >= g_lib_n)
            return f_box_i64(0);
        lib = g_libs[(uint32_t)raw_id];
    }
    name_s = f_str(args[1], &name_len);
    sig_s = f_str(args[2], &sig_len);
    if (!name_s || !sig_s)
        return f_box_i64(0);
    memset(handle_tags, 0, sizeof handle_tags);
    if (!parse_ffi_sig(sig_s, sig_len, &ret_type, arg_types, handle_tags, &nargs)) {
        fprintf(stderr, "c-func: invalid signature\n");
        return f_box_i64(0);
    }
    name_z = f_strdup_n(name_s, name_len);
    if (!name_z)
        return f_box_i64(0);
    sym = dlsym(lib, name_z);
    if (!sym) {
        const char* err = dlerror();
        fprintf(stderr, "c-func: symbol '%s' not found%s%s\n", name_z, err ? ": " : "",
                err ? err : "");
        free(name_z);
        while (nargs > 0)
            free(handle_tags[--nargs]);
        return f_box_i64(0);
    }
    if (g_func_n == g_func_cap) {
        uint32_t ncap = g_func_cap == 0 ? 32u : g_func_cap * 2u;
        FfiFunc* grown = (FfiFunc*)realloc(g_funcs, (size_t)ncap * sizeof *grown);
        if (!grown) {
            free(name_z);
            while (nargs > 0)
                free(handle_tags[--nargs]);
            return f_box_i64(0);
        }
        g_funcs = grown;
        g_func_cap = ncap;
    }
    fidx = g_func_n++;
    memset(&g_funcs[fidx], 0, sizeof g_funcs[fidx]);
    g_funcs[fidx].sym = sym;
    g_funcs[fidx].name = name_z;
    g_funcs[fidx].ret_type = ret_type;
    g_funcs[fidx].nargs = nargs;
    g_funcs[fidx].convention = 0;
    memcpy(g_funcs[fidx].arg_types, arg_types, sizeof arg_types);
    memcpy(g_funcs[fidx].handle_tags, handle_tags, sizeof handle_tags);
    {
        char* sig_z = f_strdup_n(sig_s, sig_len);
        if (sig_z != 0) {
            aura_ext_note_cfunc(name_z, sig_z, sym);
            free(sig_z);
        }
    }
    return f_ref(AURA_RT_TY_FFI_FN, (uint64_t)fidx);
}

static int64_t prim_c_alloc(int64_t* args, uint32_t argc) {
    int64_t n;
    void* p;
    if (argc < 1 || !AURA_IS_FIXNUM(args[0]))
        return f_err("c-alloc: expected byte size");
    n = aura_rt_unbox_fixnum(args[0]);
    if (n <= 0)
        return f_err("c-alloc: size must be positive");
    p = calloc(1, (size_t)n);
    if (!p)
        return f_err("c-alloc: out of memory");
    return opaque_alloc_slot(p, (size_t)n, 1, 0, 0, 0, 0);
}

static int64_t prim_c_close_slot(int64_t v, int return_bool) {
    int stale = 0;
    FfiOpaque* op = opaque_resolve(v, &stale);
    if (!op) {
        if (return_bool)
            return AURA_V_FALSE;
        return AURA_V_VOID;
    }
    if (op->is_handle) {
        void* ptr = op->ptr;
        void* fin = op->finalizer_sym;
        op->live = 0;
        op->ptr = 0;
        op->finalizer_sym = 0;
        if (fin)
            run_finalizer_sym(fin, ptr);
        return return_bool ? AURA_V_TRUE : AURA_V_VOID;
    }
    if (op->owned_malloc && op->ptr)
        free(op->ptr);
    op->live = 0;
    op->ptr = 0;
    op->size = 0;
    return return_bool ? AURA_V_TRUE : AURA_V_VOID;
}

static int64_t prim_c_view(int64_t* args, uint32_t argc) {
    int64_t off;
    int64_t cnt;
    int kind;
    int esz;
    uint32_t owner_slot;
    uint32_t owner_gen;
    size_t base_off = 0;
    size_t bound_bytes = 0;
    uint32_t vid;

    if (argc < 4 || !AURA_IS_FIXNUM(args[1]) || !AURA_IS_FIXNUM(args[2]))
        return f_err("c-view: expected (c-view ptr off count kind [len])");
    off = aura_rt_unbox_fixnum(args[1]);
    cnt = aura_rt_unbox_fixnum(args[2]);
    kind = parse_view_kind(args[3]);
    if (off < 0 || cnt < 0 || kind < 0)
        return f_err("c-view: invalid offset, count, or kind");
    esz = view_elem_size(kind);

    if (f_is_ty(args[0], AURA_RT_TY_OPAQUE)) {
        int stale = 0;
        FfiOpaque* op = opaque_resolve(args[0], &stale);
        if (!op)
            return f_err(stale ? "c-view: stale opaque" : "c-view: expected opaque or view");
        owner_slot = opaque_slot_of(args[0]);
        owner_gen = opaque_gen_of(args[0]);
        bound_bytes = op->size;
        if (argc >= 5 && AURA_IS_FIXNUM(args[4])) {
            int64_t explicit_len = aura_rt_unbox_fixnum(args[4]);
            if (explicit_len < 0)
                return f_err("c-view: negative length");
            bound_bytes = (size_t)explicit_len;
        }
    } else if (f_is_ty(args[0], AURA_RT_TY_VIEW)) {
        uint64_t pvid = f_ref_idx(args[0]);
        if (pvid >= g_view_n)
            return f_err("c-view: invalid parent view");
        owner_slot = g_views[pvid].owner_slot;
        owner_gen = g_views[pvid].owner_gen;
        base_off = g_views[pvid].offset;
        bound_bytes = g_views[pvid].count * (size_t)view_elem_size(g_views[pvid].kind);
    } else {
        return f_err("c-view: expected opaque or view");
    }

    if ((size_t)off + (size_t)cnt * (size_t)esz > bound_bytes)
        return f_err("c-view: range exceeds owner bounds");
    if (g_view_n == g_view_cap) {
        uint32_t ncap = g_view_cap == 0 ? 32u : g_view_cap * 2u;
        FfiView* grown = (FfiView*)realloc(g_views, (size_t)ncap * sizeof *grown);
        if (!grown)
            return f_err("c-view: out of memory");
        g_views = grown;
        g_view_cap = ncap;
    }
    vid = g_view_n++;
    g_views[vid].owner_slot = owner_slot;
    g_views[vid].owner_gen = owner_gen;
    g_views[vid].offset = base_off + (size_t)off;
    g_views[vid].count = (size_t)cnt;
    g_views[vid].kind = kind;
    return f_ref(AURA_RT_TY_VIEW, (uint64_t)vid);
}

static unsigned char* view_resolve_elem(int64_t vv, int64_t idx_v, int* kind_out) {
    uint64_t vid;
    const FfiView* vw;
    int64_t idx;
    const FfiOpaque* op;
    if (!f_is_ty(vv, AURA_RT_TY_VIEW) || !AURA_IS_FIXNUM(idx_v))
        return 0;
    vid = f_ref_idx(vv);
    if (vid >= g_view_n)
        return 0;
    vw = &g_views[vid];
    if (vw->owner_slot >= g_opaque_n)
        return 0;
    op = &g_opaques[vw->owner_slot];
    if (!op->live || op->gen != vw->owner_gen || !op->ptr)
        return 0;
    idx = aura_rt_unbox_fixnum(idx_v);
    if (idx < 0 || (size_t)idx >= vw->count)
        return 0;
    *kind_out = vw->kind;
    return (unsigned char*)op->ptr + vw->offset + (size_t)idx * (size_t)view_elem_size(vw->kind);
}

static int64_t prim_c_view_ref(int64_t* args, uint32_t argc) {
    int kind = -1;
    unsigned char* p;
    if (argc < 2)
        return f_err("c-view-ref: expected (c-view-ref view index)");
    p = view_resolve_elem(args[0], args[1], &kind);
    if (!p)
        return f_err("c-view-ref: invalid view, freed owner, or index out of bounds");
    switch (kind) {
        case VIEW_F64: {
            double v;
            memcpy(&v, p, sizeof v);
            return aura_rt_box_f64(v);
        }
        case VIEW_I64: {
            int64_t v;
            memcpy(&v, p, sizeof v);
            return f_box_i64(v);
        }
        case VIEW_U64: {
            uint64_t v;
            memcpy(&v, p, sizeof v);
            return f_box_i64((int64_t)v);
        }
        case VIEW_I32: {
            int32_t v;
            memcpy(&v, p, sizeof v);
            return f_box_i64((int64_t)v);
        }
        case VIEW_U32: {
            uint32_t v;
            memcpy(&v, p, sizeof v);
            return f_box_i64((int64_t)v);
        }
        case VIEW_U8:
            return f_box_i64((int64_t)(*p));
        default:
            return f_err("c-view-ref: unknown view kind");
    }
}

static int64_t prim_c_view_set(int64_t* args, uint32_t argc) {
    int kind = -1;
    unsigned char* p;
    if (argc < 3)
        return f_err("c-view-set!: expected (c-view-set! view index val)");
    p = view_resolve_elem(args[0], args[1], &kind);
    if (!p)
        return f_err("c-view-set!: invalid view, freed owner, or index out of bounds");
    if (kind == VIEW_F64) {
        double v = AURA_IS_FLOAT(args[2])
                       ? aura_rt_float_of(args[2])
                       : (AURA_IS_FIXNUM(args[2]) ? (double)aura_rt_unbox_fixnum(args[2]) : 0.0);
        if (!AURA_IS_FLOAT(args[2]) && !AURA_IS_FIXNUM(args[2]))
            return f_err("c-view-set!: expected number");
        memcpy(p, &v, sizeof v);
        return AURA_V_VOID;
    }
    if (!AURA_IS_FIXNUM(args[2]))
        return f_err("c-view-set!: expected integer");
    {
        int64_t iv = aura_rt_unbox_fixnum(args[2]);
        switch (kind) {
            case VIEW_I64:
                memcpy(p, &iv, sizeof iv);
                break;
            case VIEW_U64: {
                uint64_t uv = (uint64_t)iv;
                memcpy(p, &uv, sizeof uv);
                break;
            }
            case VIEW_I32: {
                int32_t v32 = (int32_t)iv;
                memcpy(p, &v32, sizeof v32);
                break;
            }
            case VIEW_U32: {
                uint32_t u32 = (uint32_t)iv;
                memcpy(p, &u32, sizeof u32);
                break;
            }
            case VIEW_U8:
                *p = (unsigned char)(iv & 0xFF);
                break;
            default:
                break;
        }
    }
    return AURA_V_VOID;
}

static int64_t prim_c_handle(int64_t* args, uint32_t argc) {
    void* ptr = 0;
    size_t size = 0;
    void* fin_sym = 0;
    const char* tag = 0;
    size_t tag_len = 0;
    if (argc < 2)
        return f_err("c-handle: expected (c-handle ptr finalizer [tag])");
    if (f_is_ty(args[0], AURA_RT_TY_OPAQUE)) {
        int stale = 0;
        FfiOpaque* op = opaque_resolve(args[0], &stale);
        if (!op)
            return f_err("c-handle: stale or invalid opaque");
        ptr = op->ptr;
        size = op->size;
    } else if (AURA_IS_FIXNUM(args[0])) {
        ptr = (void*)(uintptr_t)aura_rt_unbox_fixnum(args[0]);
    } else {
        return f_err("c-handle: first arg must be opaque or int address");
    }
    if (args[1] != AURA_V_FALSE) {
        if (!f_is_ty(args[1], AURA_RT_TY_FFI_FN))
            return f_err("c-handle: finalizer must be a c-func procedure or #f");
        {
            uint64_t fidx = f_ref_idx(args[1]);
            if (fidx >= g_func_n)
                return f_err("c-handle: finalizer is not a live c-func");
            fin_sym = g_funcs[fidx].sym;
        }
    }
    if (argc >= 3 && args[2] != AURA_V_FALSE) {
        tag = f_str(args[2], &tag_len);
        if (!tag && AURA_IS_SYMBOL(args[2])) {
            tag = aura_rt_lit_at((uint64_t)AURA_SYMBOL_IDX(args[2]));
            tag_len = tag ? strlen(tag) : 0;
        }
    }
    return opaque_alloc_slot(ptr, size, 0, 1, fin_sym, tag, tag_len);
}

static const char* ext_arg_text(int64_t value, size_t* len) {
    if (AURA_IS_STRING(value))
        return f_str(value, len);
    return 0;
}

static int64_t prim_ext_load(int64_t* args, uint32_t argc) {
    size_t path_len = 0;
    size_t owner_len = 0;
    const char* path;
    const char* owner;
    char* path_z;
    char* owner_z;
    char err[256];
    int image;
    if (argc < 2)
        return f_err("error: ext:load expected (ext:load path package)");
    path = ext_arg_text(args[0], &path_len);
    owner = ext_arg_text(args[1], &owner_len);
    if (path == 0 || owner == 0)
        return f_err("error: ext:load expected (ext:load path package)");
    path_z = f_strdup_n(path, path_len);
    owner_z = f_strdup_n(owner, owner_len);
    if (path_z == 0 || owner_z == 0) {
        free(path_z);
        free(owner_z);
        return f_err("error: out of memory");
    }
    err[0] = '\0';
    image = aura_ext_load(path_z, owner_z, err, sizeof err);
    free(path_z);
    free(owner_z);
    if (image <= 0)
        return f_err(err[0] != '\0' ? err : "error: extension load failed");
    return f_box_i64(image);
}

static int grow_funcs(void) {
    uint32_t ncap = g_func_cap == 0 ? 32u : g_func_cap * 2u;
    FfiFunc* grown = (FfiFunc*)realloc(g_funcs, (size_t)ncap * sizeof *grown);
    if (grown == 0)
        return -1;
    g_funcs = grown;
    g_func_cap = ncap;
    return 0;
}

static int64_t prim_ext_func(int64_t* args, uint32_t argc) {
    size_t name_len = 0;
    const char* name;
    char* name_z;
    aura_ext_sym sym;
    uint32_t fidx;
    int image;
    if (argc < 2 || !AURA_IS_FIXNUM(args[0]))
        return f_err("error: ext:func expected (ext:func image name)");
    image = (int)aura_rt_unbox_fixnum(args[0]);
    name = ext_arg_text(args[1], &name_len);
    if (name == 0)
        return f_err("error: ext:func expected (ext:func image name)");
    name_z = f_strdup_n(name, name_len);
    if (name_z == 0)
        return f_err("error: out of memory");
    memset(&sym, 0, sizeof sym);
    if (aura_ext_lookup(image, name_z, &sym) == 0 || sym.fn == 0) {
        char message[256];
        snprintf(message, sizeof message, "error: primitive \"%s\" is not registered", name_z);
        free(name_z);
        return f_err(message);
    }
    free(name_z);
    if (g_func_n == g_func_cap && grow_funcs() != 0)
        return f_err("error: out of memory");
    fidx = g_func_n++;
    memset(&g_funcs[fidx], 0, sizeof g_funcs[fidx]);
    g_funcs[fidx].sym = sym.fn;
    g_funcs[fidx].name = f_strdup_n(sym.name, strlen(sym.name));
    g_funcs[fidx].ret_type = 8;
    g_funcs[fidx].nargs = sym.nargs;
    g_funcs[fidx].convention = 1;
    if (g_funcs[fidx].name == 0)
        return f_err("error: out of memory");
    return f_ref(AURA_RT_TY_FFI_FN, (uint64_t)fidx);
}

static int64_t prim_ext_registered(int64_t* args, uint32_t argc) {
    size_t name_len = 0;
    const char* name;
    char* name_z;
    int found;
    if (argc < 1)
        return AURA_V_FALSE;
    name = ext_arg_text(args[0], &name_len);
    if (name == 0)
        return AURA_V_FALSE;
    name_z = f_strdup_n(name, name_len);
    if (name_z == 0)
        return AURA_V_FALSE;
    found = aura_ext_is_registered(name_z);
    free(name_z);
    return found ? AURA_V_TRUE : AURA_V_FALSE;
}

static aura_v ext_make_int(int64_t number) {
    return f_box_i64(number);
}

static int ext_as_int(aura_v value, int64_t* out) {
    if (out == 0 || !AURA_IS_FIXNUM(value))
        return -1;
    *out = aura_rt_unbox_fixnum(value);
    return 0;
}

static aura_v ext_make_float(double number) {
    return aura_rt_box_f64(number);
}

static int ext_as_float(aura_v value, double* out) {
    if (out == 0 || !AURA_IS_FLOAT(value))
        return -1;
    *out = aura_rt_float_of(value);
    return 0;
}

static aura_v ext_make_string(const char* bytes, size_t len) {
    if (g_host.string == 0)
        return AURA_V_VOID;
    return g_host.string(bytes != 0 ? bytes : "", len);
}

static int ext_string_data(aura_v value, const char** data, size_t* len) {
    size_t n = 0;
    const char* text = f_str(value, &n);
    if (text == 0 || data == 0)
        return -1;
    *data = text;
    if (len != 0)
        *len = n;
    return 0;
}

static aura_v ext_make_error(const char* message) {
    if (g_host.type_error == 0)
        return AURA_V_VOID;
    return g_host.type_error(message != 0 ? message : "extension error");
}

static int ext_bytes_view(aura_v value, aura_bytes_view* out) {
    void* raw = 0;
    size_t count = 0;
    size_t n = 0;
    const char* text;
    if (out == 0)
        return -1;
    memset(out, 0, sizeof *out);
    text = f_str(value, &n);
    if (text != 0) {
        out->data = (const uint8_t*)text;
        out->len = n;
        return 0;
    }
    if (aura_ext_blob_view(value, AURA_EXT_BLOB_BYTES, &raw, &count) != 0)
        return -1;
    out->data = (const uint8_t*)raw;
    out->len = count;
    return 0;
}

static int ext_f64_view(aura_v value, aura_f64_view* out) {
    void* raw = 0;
    size_t count = 0;
    if (out == 0)
        return -1;
    memset(out, 0, sizeof *out);
    if (aura_ext_blob_view(value, AURA_EXT_BLOB_F64, &raw, &count) != 0)
        return -1;
    out->data = (const double*)raw;
    out->len = count;
    return 0;
}

static int ext_f32_view(aura_v value, aura_f32_view* out) {
    void* raw = 0;
    size_t count = 0;
    if (out == 0)
        return -1;
    memset(out, 0, sizeof *out);
    if (aura_ext_blob_view(value, AURA_EXT_BLOB_F32, &raw, &count) != 0)
        return -1;
    out->data = (const float*)raw;
    out->len = count;
    return 0;
}

static aura_v ext_make_handle(void* ptr, void (*finalizer)(void*)) {
    void* slot = 0;
    if (ptr == 0)
        return ext_make_error("make_handle: null");
    if (finalizer != 0)
        memcpy(&slot, &finalizer, sizeof slot);
    return opaque_alloc_slot(ptr, 0, 0, 1, slot, "ext", 3);
}

static int ext_handle_ptr(aura_v value, void** out) {
    int stale = 0;
    FfiOpaque* op;
    if (out == 0)
        return -1;
    op = opaque_resolve(value, &stale);
    if (op == 0 || op->ptr == 0)
        return -1;
    *out = op->ptr;
    return 0;
}

static aura_v aura_ext_host_make_bytes_rt(const uint8_t* bytes, size_t len);
static aura_v aura_ext_host_make_f64_rt(const double* data, size_t len);
static aura_v aura_ext_host_make_f32_rt(const float* data, size_t len);

static void ffi_install_ext_host(void) {
    aura_host_api api;
    if (g_host.string == 0 && g_host.type_error == 0 && g_host.bytes == 0) {
        aura_ext_set_host(0);
        return;
    }
    memset(&api, 0, sizeof api);
    api.size = (uint32_t)sizeof api;
    api.abi = AURA_EXT_ABI;
    api.value_abi = AURA_VALUE_ABI;
    api.make_int = ext_make_int;
    api.as_int = ext_as_int;
    api.make_float = ext_make_float;
    api.as_float = ext_as_float;
    api.make_string = ext_make_string;
    api.string_data = ext_string_data;
    api.make_bytes = aura_ext_host_make_bytes_rt;
    api.bytes_view = ext_bytes_view;
    api.make_f64_vector = aura_ext_host_make_f64_rt;
    api.f64_view = ext_f64_view;
    api.make_f32_vector = aura_ext_host_make_f32_rt;
    api.f32_view = ext_f32_view;
    api.make_error = ext_make_error;
    api.make_handle = ext_make_handle;
    api.handle_ptr = ext_handle_ptr;
    api.wait_fd = aura_ext_wait_fd_stub;
    api.offload = aura_ext_offload_inline;
    aura_ext_set_host(&api);
}

static aura_v aura_ext_host_make_bytes_rt(const uint8_t* bytes, size_t len) {
    return aura_ext_blob_make(bytes, 1, len, AURA_EXT_BLOB_BYTES);
}

static aura_v aura_ext_host_make_f64_rt(const double* data, size_t len) {
    return aura_ext_blob_make(data, sizeof(double), len, AURA_EXT_BLOB_F64);
}

static aura_v aura_ext_host_make_f32_rt(const float* data, size_t len) {
    return aura_ext_blob_make(data, sizeof(float), len, AURA_EXT_BLOB_F32);
}

static const char* const k_ffi_prims[] = {
    "c-load",    "c-func",        "c-alloc",        "c-free",        "c-opaque",
    "c-opaque?", "c-opaque->int", "c-struct-size",  "c-struct-set!", "c-struct-ref",
    "c-view",    "c-view?",       "c-view-length",  "c-view-ref",    "c-view-set!",
    "c-handle",  "c-close!",      "c-handle-live?", "c-handle-tag",
    "ext:load",  "ext:func",      "ext:registered?",
};

int aura_rt_ffi_is_known_prim(const char* name) {
    size_t i;
    if (!name)
        return 0;
    for (i = 0; i < sizeof k_ffi_prims / sizeof k_ffi_prims[0]; ++i) {
        if (strcmp(k_ffi_prims[i], name) == 0)
            return 1;
    }
    return 0;
}

int64_t aura_rt_ffi_apply_prim(const char* name, int64_t* args, uint32_t argc) {
    if (!name)
        return AURA_V_VOID;
    if (strcmp(name, "ext:load") == 0)
        return prim_ext_load(args, argc);
    if (strcmp(name, "ext:func") == 0)
        return prim_ext_func(args, argc);
    if (strcmp(name, "ext:registered?") == 0)
        return prim_ext_registered(args, argc);
    if (strcmp(name, "c-load") == 0)
        return prim_c_load(args, argc);
    if (strcmp(name, "c-func") == 0)
        return prim_c_func(args, argc);
    if (strcmp(name, "c-alloc") == 0)
        return prim_c_alloc(args, argc);
    if (strcmp(name, "c-free") == 0)
        return argc >= 1 ? prim_c_close_slot(args[0], 0) : AURA_V_VOID;
    if (strcmp(name, "c-opaque") == 0) {
        if (argc < 1 || !AURA_IS_FIXNUM(args[0]))
            return f_err("c-opaque: expected integer address");
        return opaque_alloc_slot((void*)(uintptr_t)aura_rt_unbox_fixnum(args[0]), 0, 0, 0, 0, 0, 0);
    }
    if (strcmp(name, "c-opaque?") == 0)
        return (argc >= 1 && f_is_ty(args[0], AURA_RT_TY_OPAQUE)) ? AURA_V_TRUE : AURA_V_FALSE;
    if (strcmp(name, "c-opaque->int") == 0) {
        int stale = 0;
        FfiOpaque* op;
        if (argc < 1)
            return f_err("c-opaque->int: expected opaque");
        op = opaque_resolve(args[0], &stale);
        if (!op)
            return f_err(stale ? "c-opaque->int: stale opaque" : "c-opaque->int: expected opaque");
        return f_box_i64((int64_t)(uintptr_t)op->ptr);
    }
    if (strcmp(name, "c-struct-size") == 0) {
        /* Conservative 8-byte alignment per field matching host c-struct-size. */
        return f_box_i64((int64_t)argc * 8);
    }
    if (strcmp(name, "c-struct-set!") == 0) {
        int stale = 0;
        FfiOpaque* op;
        int64_t off;
        if (argc < 3 || !AURA_IS_FIXNUM(args[1]))
            return f_err("c-struct-set!: expected (c-struct-set! ptr off val)");
        op = opaque_resolve(args[0], &stale);
        if (!op || !op->ptr)
            return f_err("c-struct-set!: invalid or stale opaque");
        off = aura_rt_unbox_fixnum(args[1]);
        if (off < 0 || (op->size > 0 && (size_t)off + 8 > op->size))
            return f_err("c-struct-set!: offset out of bounds");
        if (AURA_IS_FLOAT(args[2])) {
            double dv = aura_rt_float_of(args[2]);
            memcpy((unsigned char*)op->ptr + (size_t)off, &dv, sizeof dv);
        } else if (AURA_IS_FIXNUM(args[2])) {
            int64_t iv = aura_rt_unbox_fixnum(args[2]);
            memcpy((unsigned char*)op->ptr + (size_t)off, &iv, sizeof iv);
        } else {
            return f_err("c-struct-set!: unsupported value type");
        }
        return AURA_V_VOID;
    }
    if (strcmp(name, "c-struct-ref") == 0) {
        int stale = 0;
        FfiOpaque* op;
        int64_t off;
        int kind;
        if (argc < 3 || !AURA_IS_FIXNUM(args[1]))
            return f_err("c-struct-ref: expected (c-struct-ref ptr off ty)");
        op = opaque_resolve(args[0], &stale);
        if (!op || !op->ptr)
            return f_err("c-struct-ref: invalid or stale opaque");
        off = aura_rt_unbox_fixnum(args[1]);
        if (off < 0 || (op->size > 0 && (size_t)off + 8 > op->size))
            return f_err("c-struct-ref: offset out of bounds");
        kind = parse_view_kind(args[2]);
        if (kind == VIEW_F64) {
            double dv;
            memcpy(&dv, (unsigned char*)op->ptr + (size_t)off, sizeof dv);
            return aura_rt_box_f64(dv);
        }
        {
            int64_t iv;
            memcpy(&iv, (unsigned char*)op->ptr + (size_t)off, sizeof iv);
            return f_box_i64(iv);
        }
    }
    if (strcmp(name, "c-view") == 0)
        return prim_c_view(args, argc);
    if (strcmp(name, "c-view?") == 0)
        return (argc >= 1 && f_is_ty(args[0], AURA_RT_TY_VIEW)) ? AURA_V_TRUE : AURA_V_FALSE;
    if (strcmp(name, "c-view-length") == 0) {
        uint64_t vid;
        if (argc < 1 || !f_is_ty(args[0], AURA_RT_TY_VIEW))
            return f_err("c-view-length: expected view");
        vid = f_ref_idx(args[0]);
        if (vid >= g_view_n)
            return f_err("c-view-length: invalid view");
        return f_box_i64((int64_t)g_views[vid].count);
    }
    if (strcmp(name, "c-view-ref") == 0)
        return prim_c_view_ref(args, argc);
    if (strcmp(name, "c-view-set!") == 0)
        return prim_c_view_set(args, argc);
    if (strcmp(name, "c-handle") == 0)
        return prim_c_handle(args, argc);
    if (strcmp(name, "c-close!") == 0)
        return argc >= 1 ? prim_c_close_slot(args[0], 1) : AURA_V_FALSE;
    if (strcmp(name, "c-handle-live?") == 0) {
        int stale = 0;
        FfiOpaque* op = argc >= 1 ? opaque_resolve(args[0], &stale) : 0;
        return (op && op->is_handle) ? AURA_V_TRUE : AURA_V_FALSE;
    }
    if (strcmp(name, "c-handle-tag") == 0) {
        int stale = 0;
        FfiOpaque* op = argc >= 1 ? opaque_resolve(args[0], &stale) : 0;
        if (!op || !op->is_handle || !op->tag || g_host.string == 0)
            return AURA_V_FALSE;
        return g_host.string(op->tag, strlen(op->tag));
    }
    return AURA_V_VOID;
}
