/* lib/rt/hot_prims.c — Issue #5723: AOT-C (libaura_rt) bindings for
 * Aho-Corasick multi-pattern matching and f32/f64 batch vector top-k.
 *
 * Strict C17 (-std=c17 -pedantic -Wall -Werror). Shares the exact C core in
 * hot_prims_core.c with the interpreter, IR, and JIT runtimes.
 */

#include "aura_rt.h"
#include "hot_prims_core.h"

#include <stdlib.h>
#include <string.h>

static AuraRtPrimHost g_hot_host;

void aura_rt_hot_set_host(const AuraRtPrimHost* host) {
    if (host != NULL)
        g_hot_host = *host;
    else
        memset(&g_hot_host, 0, sizeof g_hot_host);
}

static int rt_as_double(int64_t v, double* out) {
    if (AURA_IS_FIXNUM(v)) {
        *out = (double)aura_rt_unbox_fixnum(v);
        return 1;
    }
    if (AURA_IS_FLOAT(v)) {
        *out = aura_rt_float_of(v);
        return 1;
    }
    return 0;
}

static const char* rt_sym_or_str(int64_t v, size_t* out_len) {
    if (AURA_IS_STRING(v) && g_hot_host.bytes != NULL)
        return g_hot_host.bytes(v, out_len);
    if (AURA_IS_SYMBOL(v)) {
        const char* s = aura_rt_lit_at((uint64_t)AURA_SYMBOL_IDX(v));
        if (s != NULL) {
            if (out_len)
                *out_len = strlen(s);
            return s;
        }
    }
    return NULL;
}

static uint32_t rt_parse_ac_flag_atom(int64_t v) {
    size_t len = 0u;
    const char* s = rt_sym_or_str(v, &len);
    if (!s)
        return 0u;
    if ((len == 9u && memcmp(s, "case-fold", 9u) == 0) ||
        (len == 10u && memcmp(s, ":case-fold", 10u) == 0))
        return AURA_AC_FLAG_CASE_FOLD;
    if ((len == 9u && memcmp(s, "fullwidth", 9u) == 0) ||
        (len == 10u && memcmp(s, ":fullwidth", 10u) == 0) ||
        (len == 10u && memcmp(s, "width-fold", 10u) == 0))
        return AURA_AC_FLAG_FULLWIDTH;
    return 0u;
}

static uint32_t rt_parse_ac_flags(int64_t v) {
    uint32_t flags = 0u;
    uint32_t vlen = 0u;
    if (AURA_IS_FIXNUM(v))
        return (uint32_t)aura_rt_unbox_fixnum(v);
    if (AURA_IS_PAIR(v)) {
        int64_t cur = v;
        while (AURA_IS_PAIR(cur)) {
            int64_t hd = AURA_V_VOID;
            int64_t tl = AURA_V_VOID;
            if (aura_rt_car(cur, &hd) != 0 || aura_rt_cdr(cur, &tl) != 0)
                break;
            flags |= rt_parse_ac_flag_atom(hd);
            cur = tl;
        }
        return flags;
    }
    if (aura_rt_vec_len(v, &vlen) == 0) {
        for (uint32_t i = 0u; i < vlen; ++i) {
            int64_t item = AURA_V_VOID;
            if (aura_rt_vec_ref(v, aura_rt_box_fixnum((int64_t)i), &item) == 0)
                flags |= rt_parse_ac_flag_atom(item);
        }
        return flags;
    }
    return rt_parse_ac_flag_atom(v);
}

static int rt_parse_metric(int64_t v) {
    size_t len = 0u;
    const char* s = rt_sym_or_str(v, &len);
    if (!s)
        return AURA_METRIC_COSINE;
    if (len > 0u && s[0] == ':') {
        ++s;
        --len;
    }
    if (len == 3u && memcmp(s, "dot", 3u) == 0)
        return AURA_METRIC_DOT;
    if (len == 2u && memcmp(s, "l2", 2u) == 0)
        return AURA_METRIC_L2;
    if (len == 5u && memcmp(s, "l2-sq", 5u) == 0)
        return AURA_METRIC_L2_SQ;
    return AURA_METRIC_COSINE;
}

static int rt_extract_1d_f64(int64_t v, double** out_buf, size_t* out_dim) {
    uint32_t vlen = 0u;
    if (aura_rt_vec_len(v, &vlen) == 0) {
        if (vlen == 0u)
            return 0;
        double* buf = (double*)malloc((size_t)vlen * sizeof(double));
        if (!buf)
            return 0;
        for (uint32_t i = 0u; i < vlen; ++i) {
            int64_t elem = AURA_V_VOID;
            if (aura_rt_vec_ref(v, aura_rt_box_fixnum((int64_t)i), &elem) != 0 ||
                !rt_as_double(elem, &buf[i])) {
                free(buf);
                return 0;
            }
        }
        *out_buf = buf;
        *out_dim = (size_t)vlen;
        return 1;
    }
    if (AURA_IS_PAIR(v)) {
        size_t cap = 16u;
        size_t n = 0u;
        double* buf = (double*)malloc(cap * sizeof(double));
        if (!buf)
            return 0;
        int64_t cur = v;
        while (AURA_IS_PAIR(cur)) {
            int64_t hd = AURA_V_VOID;
            int64_t tl = AURA_V_VOID;
            if (aura_rt_car(cur, &hd) != 0 || aura_rt_cdr(cur, &tl) != 0) {
                free(buf);
                return 0;
            }
            if (n >= cap) {
                cap *= 2u;
                double* tmp = (double*)realloc(buf, cap * sizeof(double));
                if (!tmp) {
                    free(buf);
                    return 0;
                }
                buf = tmp;
            }
            if (!rt_as_double(hd, &buf[n])) {
                free(buf);
                return 0;
            }
            n++;
            cur = tl;
        }
        if (n == 0u) {
            free(buf);
            return 0;
        }
        *out_buf = buf;
        *out_dim = n;
        return 1;
    }
    return 0;
}

static int rt_extract_matrix_f64(int64_t v, double** out_buf, size_t* out_rows, size_t* out_dim) {
    /* Accept vector-of-vectors or list-of-vectors/lists */
    size_t rows = 0u;
    int64_t* row_vals = NULL;
    uint32_t vlen = 0u;
    if (aura_rt_vec_len(v, &vlen) == 0) {
        if (vlen == 0u)
            return 0;
        row_vals = (int64_t*)malloc((size_t)vlen * sizeof(int64_t));
        if (!row_vals)
            return 0;
        for (uint32_t i = 0u; i < vlen; ++i) {
            if (aura_rt_vec_ref(v, aura_rt_box_fixnum((int64_t)i), &row_vals[i]) != 0) {
                free(row_vals);
                return 0;
            }
        }
        rows = (size_t)vlen;
    } else if (AURA_IS_PAIR(v)) {
        size_t cap = 16u;
        row_vals = (int64_t*)malloc(cap * sizeof(int64_t));
        if (!row_vals)
            return 0;
        int64_t cur = v;
        while (AURA_IS_PAIR(cur)) {
            int64_t hd = AURA_V_VOID;
            int64_t tl = AURA_V_VOID;
            if (aura_rt_car(cur, &hd) != 0 || aura_rt_cdr(cur, &tl) != 0) {
                free(row_vals);
                return 0;
            }
            if (rows >= cap) {
                cap *= 2u;
                int64_t* tmp = (int64_t*)realloc(row_vals, cap * sizeof(int64_t));
                if (!tmp) {
                    free(row_vals);
                    return 0;
                }
                row_vals = tmp;
            }
            row_vals[rows++] = hd;
            cur = tl;
        }
        if (rows == 0u) {
            free(row_vals);
            return 0;
        }
    } else {
        return 0;
    }

    double* first = NULL;
    size_t dim = 0u;
    if (!rt_extract_1d_f64(row_vals[0], &first, &dim) || dim == 0u) {
        free(first);
        free(row_vals);
        return 0;
    }
    if (rows > SIZE_MAX / dim) {
        free(first);
        free(row_vals);
        return 0;
    }
    double* mat = (double*)malloc(rows * dim * sizeof(double));
    if (!mat) {
        free(first);
        free(row_vals);
        return 0;
    }
    memcpy(mat, first, dim * sizeof(double));
    free(first);

    for (size_t r = 1u; r < rows; ++r) {
        double* rv = NULL;
        size_t rdim = 0u;
        if (!rt_extract_1d_f64(row_vals[r], &rv, &rdim) || rdim != dim) {
            free(rv);
            free(mat);
            free(row_vals);
            return 0;
        }
        memcpy(mat + r * dim, rv, dim * sizeof(double));
        free(rv);
    }
    free(row_vals);
    *out_buf = mat;
    *out_rows = rows;
    *out_dim = dim;
    return 1;
}

static int64_t rt_ac_build(int64_t* args, uint32_t argc) {
    if (argc < 1u || g_hot_host.bytes == NULL)
        return AURA_V_VOID;
    uint32_t flags = 0u;
    for (uint32_t i = 1u; i < argc; ++i)
        flags |= rt_parse_ac_flags(args[i]);

    size_t cap = 32u;
    size_t n = 0u;
    const char** ptrs = (const char**)malloc(cap * sizeof(const char*));
    size_t* lens = (size_t*)malloc(cap * sizeof(size_t));
    if (!ptrs || !lens) {
        free(ptrs);
        free(lens);
        return AURA_V_VOID;
    }

    uint32_t vlen = 0u;
    if (aura_rt_vec_len(args[0], &vlen) == 0) {
        if (vlen > cap) {
            const char** tp = (const char**)realloc(ptrs, (size_t)vlen * sizeof(const char*));
            size_t* tl = (size_t*)realloc(lens, (size_t)vlen * sizeof(size_t));
            if (!tp || !tl) {
                free(tp ? tp : ptrs);
                free(tl ? tl : lens);
                return AURA_V_VOID;
            }
            ptrs = tp;
            lens = tl;
            cap = (size_t)vlen;
        }
        for (uint32_t i = 0u; i < vlen; ++i) {
            int64_t item = AURA_V_VOID;
            size_t slen = 0u;
            const char* s = NULL;
            if (aura_rt_vec_ref(args[0], aura_rt_box_fixnum((int64_t)i), &item) == 0 &&
                AURA_IS_STRING(item))
                s = g_hot_host.bytes(item, &slen);
            ptrs[n] = s ? s : "";
            lens[n] = s ? slen : 0u;
            n++;
        }
    } else if (AURA_IS_PAIR(args[0])) {
        int64_t cur = args[0];
        while (AURA_IS_PAIR(cur)) {
            int64_t hd = AURA_V_VOID;
            int64_t tl = AURA_V_VOID;
            size_t slen = 0u;
            const char* s = NULL;
            if (aura_rt_car(cur, &hd) != 0 || aura_rt_cdr(cur, &tl) != 0)
                break;
            if (n >= cap) {
                cap *= 2u;
                const char** tp = (const char**)realloc(ptrs, cap * sizeof(const char*));
                size_t* tln = (size_t*)realloc(lens, cap * sizeof(size_t));
                if (!tp || !tln) {
                    free(tp ? tp : ptrs);
                    free(tln ? tln : lens);
                    return AURA_V_VOID;
                }
                ptrs = tp;
                lens = tln;
            }
            if (AURA_IS_STRING(hd))
                s = g_hot_host.bytes(hd, &slen);
            ptrs[n] = s ? s : "";
            lens[n] = s ? slen : 0u;
            n++;
            cur = tl;
        }
    } else if (args[0] != AURA_V_VOID) {
        free(ptrs);
        free(lens);
        return AURA_V_VOID;
    }

    int64_t h = aura_ac_build(ptrs, lens, n, flags);
    free(ptrs);
    free(lens);
    return h > 0 ? aura_rt_box_fixnum(h) : AURA_V_VOID;
}

static int64_t rt_ac_find_all(int64_t* args, uint32_t argc) {
    if (argc < 2u || !AURA_IS_FIXNUM(args[0]) || !AURA_IS_STRING(args[1]) ||
        g_hot_host.bytes == NULL)
        return AURA_V_VOID;
    int64_t h = aura_rt_unbox_fixnum(args[0]);
    size_t tlen = 0u;
    const char* text = g_hot_host.bytes(args[1], &tlen);
    if (!text)
        return AURA_V_VOID;

    AuraAcMatch* matches = NULL;
    size_t mcount = 0u;
    if (aura_ac_find_all(h, text, tlen, &matches, &mcount) != 0)
        return AURA_V_VOID;

    int64_t slots[2] = {AURA_V_VOID, AURA_V_VOID};
    AuraRtFrame frame;
    aura_rt_frame_push(&frame, slots, 2u);
    for (size_t i = mcount; i > 0u; --i) {
        int64_t pos_v = aura_rt_box_fixnum(matches[i - 1u].pos);
        int64_t pid_v = aura_rt_box_fixnum(matches[i - 1u].pat_id);
        if (aura_rt_cons(pos_v, pid_v, &slots[1]) != 0 ||
            aura_rt_cons(slots[1], slots[0], &slots[0]) != 0) {
            slots[0] = AURA_V_VOID;
            break;
        }
    }
    aura_rt_frame_pop(&frame);
    aura_ac_free_matches(matches);
    return slots[0];
}

static int64_t rt_vec_pack_1d(int64_t* args, uint32_t argc, int is_f32) {
    if (argc < 1u)
        return AURA_V_VOID;
    double* buf = NULL;
    size_t dim = 0u;
    if (!rt_extract_1d_f64(args[0], &buf, &dim))
        return AURA_V_VOID;
    int64_t h = is_f32 ? aura_vec_pack_f32_from_f64(buf, 1u, dim) : aura_vec_pack_f64(buf, 1u, dim);
    free(buf);
    return h > 0 ? aura_rt_box_fixnum(h) : AURA_V_VOID;
}

static int64_t rt_vec_pack_mat(int64_t* args, uint32_t argc, int is_f32) {
    if (argc < 1u)
        return AURA_V_VOID;
    double* mat = NULL;
    size_t rows = 0u;
    size_t dim = 0u;
    if (argc >= 3u && AURA_IS_FIXNUM(args[0]) && AURA_IS_FIXNUM(args[1])) {
        int64_t r = aura_rt_unbox_fixnum(args[0]);
        int64_t d = aura_rt_unbox_fixnum(args[1]);
        size_t flat_n = 0u;
        if (r <= 0 || d <= 0 || !rt_extract_1d_f64(args[2], &mat, &flat_n) ||
            flat_n != (size_t)r * (size_t)d) {
            free(mat);
            return AURA_V_VOID;
        }
        rows = (size_t)r;
        dim = (size_t)d;
    } else if (!rt_extract_matrix_f64(args[0], &mat, &rows, &dim)) {
        return AURA_V_VOID;
    }
    int64_t h =
        is_f32 ? aura_vec_pack_f32_from_f64(mat, rows, dim) : aura_vec_pack_f64(mat, rows, dim);
    free(mat);
    return h > 0 ? aura_rt_box_fixnum(h) : AURA_V_VOID;
}

static int64_t rt_vec_topk(int64_t* args, uint32_t argc) {
    if (argc < 3u || !AURA_IS_FIXNUM(args[2]))
        return AURA_V_VOID;
    int64_t k_raw = aura_rt_unbox_fixnum(args[2]);
    if (k_raw <= 0)
        return AURA_V_VOID;
    size_t k = (size_t)k_raw;
    int metric = argc >= 4u ? rt_parse_metric(args[3]) : AURA_METRIC_COSINE;

    int64_t corpus_h = 0;
    int temp_corpus = 0;
    if (AURA_IS_FIXNUM(args[1])) {
        corpus_h = aura_rt_unbox_fixnum(args[1]);
    } else {
        double* mat = NULL;
        size_t rows = 0u, dim = 0u;
        if (!rt_extract_matrix_f64(args[1], &mat, &rows, &dim))
            return AURA_V_VOID;
        corpus_h = aura_vec_pack_f64(mat, rows, dim);
        free(mat);
        if (corpus_h <= 0)
            return AURA_V_VOID;
        temp_corpus = 1;
    }

    size_t c_rows = 0u, c_dim = 0u;
    if (!aura_vec_info(corpus_h, NULL, &c_rows, &c_dim)) {
        if (temp_corpus)
            aura_vec_release(corpus_h);
        return AURA_V_VOID;
    }
    size_t keep = k < c_rows ? k : c_rows;
    AuraTopKItem* items = (AuraTopKItem*)malloc((keep > 0u ? keep : 1u) * sizeof(AuraTopKItem));
    if (!items) {
        if (temp_corpus)
            aura_vec_release(corpus_h);
        return AURA_V_VOID;
    }

    size_t out_n = 0u;
    int rc = -1;
    if (AURA_IS_FIXNUM(args[0])) {
        rc = aura_vec_topk_handles(aura_rt_unbox_fixnum(args[0]), corpus_h, keep, metric, items,
                                   &out_n);
    } else {
        double* qbuf = NULL;
        size_t qdim = 0u;
        if (rt_extract_1d_f64(args[0], &qbuf, &qdim)) {
            rc = aura_vec_topk_query_f64(qbuf, qdim, corpus_h, keep, metric, items, &out_n);
            free(qbuf);
        }
    }
    if (temp_corpus)
        aura_vec_release(corpus_h);
    if (rc != 0) {
        free(items);
        return AURA_V_VOID;
    }

    int64_t slots[2] = {AURA_V_VOID, AURA_V_VOID};
    AuraRtFrame frame;
    aura_rt_frame_push(&frame, slots, 2u);
    for (size_t i = out_n; i > 0u; --i) {
        int64_t idx_v = aura_rt_box_fixnum(items[i - 1u].index);
        int64_t sc_v = aura_rt_box_f64(items[i - 1u].score);
        if (aura_rt_cons(idx_v, sc_v, &slots[1]) != 0 ||
            aura_rt_cons(slots[1], slots[0], &slots[0]) != 0) {
            slots[0] = AURA_V_VOID;
            break;
        }
    }
    aura_rt_frame_pop(&frame);
    free(items);
    return slots[0];
}

static int64_t rt_vec_pair_op(int64_t* args, uint32_t argc, int metric) {
    if (argc < 2u)
        return AURA_V_VOID;
    if (AURA_IS_FIXNUM(args[0]) && AURA_IS_FIXNUM(args[1])) {
        double val = 0.0;
        if (aura_vec_pair_metric_handles(aura_rt_unbox_fixnum(args[0]),
                                         aura_rt_unbox_fixnum(args[1]), metric, &val) != 0)
            return AURA_V_VOID;
        return aura_rt_box_f64(val);
    }
    double *a = NULL, *b = NULL;
    size_t da = 0u, db = 0u;
    if (!rt_extract_1d_f64(args[0], &a, &da) || !rt_extract_1d_f64(args[1], &b, &db) || da != db) {
        free(a);
        free(b);
        return AURA_V_VOID;
    }
    double val = aura_vec_pair_metric_f64(a, b, da, metric);
    free(a);
    free(b);
    return aura_rt_box_f64(val);
}

int aura_rt_hot_is_known_prim(const char* name) {
    static const char* const kNames[] = {
        "ac:build",     "ac:find-all",  "ac:pattern-count", "ac:release!",
        "vec:f32-pack", "vec:f64-pack", "vec:f32-matrix",   "vec:f64-matrix",
        "vec:top-k",    "vec:cosine",   "vec:l2",           "vec:release!",
    };
    if (!name)
        return 0;
    for (size_t i = 0u; i < sizeof kNames / sizeof kNames[0]; ++i) {
        if (strcmp(kNames[i], name) == 0)
            return 1;
    }
    return 0;
}

int64_t aura_rt_hot_apply_prim(const char* name, int64_t* args, uint32_t argc) {
    if (!name)
        return AURA_V_VOID;
    if (strcmp(name, "ac:build") == 0)
        return rt_ac_build(args, argc);
    if (strcmp(name, "ac:find-all") == 0)
        return rt_ac_find_all(args, argc);
    if (strcmp(name, "ac:pattern-count") == 0) {
        if (argc < 1u || !AURA_IS_FIXNUM(args[0]))
            return AURA_V_VOID;
        int64_t n = aura_ac_pattern_count(aura_rt_unbox_fixnum(args[0]));
        return n >= 0 ? aura_rt_box_fixnum(n) : AURA_V_VOID;
    }
    if (strcmp(name, "ac:release!") == 0) {
        if (argc < 1u || !AURA_IS_FIXNUM(args[0]))
            return AURA_V_FALSE;
        return aura_ac_release(aura_rt_unbox_fixnum(args[0])) ? AURA_V_TRUE : AURA_V_FALSE;
    }
    if (strcmp(name, "vec:f32-pack") == 0)
        return rt_vec_pack_1d(args, argc, 1);
    if (strcmp(name, "vec:f64-pack") == 0)
        return rt_vec_pack_1d(args, argc, 0);
    if (strcmp(name, "vec:f32-matrix") == 0)
        return rt_vec_pack_mat(args, argc, 1);
    if (strcmp(name, "vec:f64-matrix") == 0)
        return rt_vec_pack_mat(args, argc, 0);
    if (strcmp(name, "vec:top-k") == 0)
        return rt_vec_topk(args, argc);
    if (strcmp(name, "vec:cosine") == 0)
        return rt_vec_pair_op(args, argc, AURA_METRIC_COSINE);
    if (strcmp(name, "vec:l2") == 0)
        return rt_vec_pair_op(args, argc, AURA_METRIC_L2);
    if (strcmp(name, "vec:release!") == 0) {
        if (argc < 1u || !AURA_IS_FIXNUM(args[0]))
            return AURA_V_FALSE;
        return aura_vec_release(aura_rt_unbox_fixnum(args[0])) ? AURA_V_TRUE : AURA_V_FALSE;
    }
    return AURA_V_VOID;
}
