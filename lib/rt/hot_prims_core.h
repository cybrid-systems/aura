/* lib/rt/hot_prims_core.h — Issue #5723: Native hot-path primitives core
 *
 * Shared pure-C17 implementation of:
 *   1. Immutable Aho-Corasick multi-pattern matcher (UTF-8 codepoints,
 *      optional case folding and fullwidth/halfwidth normalization).
 *   2. Packed f32/f64 vector & matrix store + batch top-k search
 *      (cosine, dot, l2, l2-sq) with runtime AVX2+FMA dispatch.
 *
 * Linked directly into both the `aura` host binary (Interpreter / IR / JIT)
 * and `libaura_rt` (--emit-binary AOT-C) so all execution modes share one
 * implementation with identical semantics.
 */
#ifndef AURA_RT_HOT_PRIMS_CORE_H
#define AURA_RT_HOT_PRIMS_CORE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── Aho-Corasick flags & match record ─────────────────────────── */

enum {
    AURA_AC_FLAG_CASE_FOLD = 1u << 0,
    AURA_AC_FLAG_FULLWIDTH = 1u << 1,
};

typedef struct AuraAcMatch {
    int64_t pos;    /* 0-based UTF-8 codepoint start offset in text */
    int64_t pat_id; /* 0-based pattern index from build list */
} AuraAcMatch;

/* Build an immutable Aho-Corasick automaton from `n` UTF-8 patterns.
 * Returns handle > 0 on success, 0 on invalid input or OOM. */
int64_t aura_ac_build(const char* const* patterns, const size_t* lens, size_t n, uint32_t flags);

/* Find all matches in `text[0..text_len)` ordered by (end_pos, pat_id).
 * Writes heap-allocated array to `*out_matches` and count to `*out_count`.
 * Caller must free `*out_matches` with `aura_ac_free_matches`.
 * Returns 0 on success, -1 on invalid handle or OOM. */
int aura_ac_find_all(int64_t handle, const char* text, size_t text_len, AuraAcMatch** out_matches,
                     size_t* out_count);

void aura_ac_free_matches(AuraAcMatch* matches);

/* Number of patterns in handle, or -1 if invalid. */
int64_t aura_ac_pattern_count(int64_t handle);

/* Release a handle (thread-safe; returns 1 if released, 0 if invalid). */
int aura_ac_release(int64_t handle);

/* ── Packed f32/f64 vector & matrix top-k engine ───────────────── */

enum {
    AURA_VEC_F32 = 0,
    AURA_VEC_F64 = 1,
};

enum {
    AURA_METRIC_COSINE = 0,
    AURA_METRIC_DOT = 1,
    AURA_METRIC_L2 = 2,
    AURA_METRIC_L2_SQ = 3,
};

typedef struct AuraTopKItem {
    int64_t index;
    double score;
} AuraTopKItem;

/* Pack a contiguous rows x dim f32 or f64 buffer (copied and 32-byte aligned,
 * with precomputed per-row inverse L2 norms for fast cosine search).
 * Returns handle > 0 on success, 0 on error. */
int64_t aura_vec_pack_f32(const float* data, size_t rows, size_t dim);
int64_t aura_vec_pack_f64(const double* data, size_t rows, size_t dim);
int64_t aura_vec_pack_f32_from_f64(const double* data, size_t rows, size_t dim);

/* Query metadata of a packed vector/matrix handle. Returns 1 if valid, 0 otherwise. */
int aura_vec_info(int64_t handle, int* out_dtype, size_t* out_rows, size_t* out_dim);

/* Release a packed vector/matrix handle. Returns 1 if released, 0 if invalid. */
int aura_vec_release(int64_t handle);

/* Batch top-k search: query handle (1 x dim) against corpus handle (N x dim).
 * Writes up to `k` best results into `out_items` (sorted best-first) and sets
 * `*out_count`. Returns 0 on success, -1 on handle/dimension mismatch. */
int aura_vec_topk_handles(int64_t query_handle, int64_t corpus_handle, size_t k, int metric,
                          AuraTopKItem* out_items, size_t* out_count);

/* Batch top-k search using a caller-provided f64 query array against a packed
 * corpus handle (f32 or f64). Zero handle allocation needed for one-off queries. */
int aura_vec_topk_query_f64(const double* query, size_t qdim, int64_t corpus_handle, size_t k,
                            int metric, AuraTopKItem* out_items, size_t* out_count);

/* Single-pair distance / similarity on raw f64 arrays (cosine, dot, l2, l2-sq). */
double aura_vec_pair_metric_f64(const double* a, const double* b, size_t dim, int metric);

/* Single-pair distance / similarity on two 1D packed handles. Returns 0 on success. */
int aura_vec_pair_metric_handles(int64_t ha, int64_t hb, int metric, double* out_val);

#ifdef __cplusplus
}
#endif

#endif /* AURA_RT_HOT_PRIMS_CORE_H */
