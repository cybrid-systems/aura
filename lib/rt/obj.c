#include "aura_rt.h"

#include <string.h>

/* Closures, cells, vectors, the float pool, and the program literal
 * table (#5553). The table is both the string pool and the symbol
 * intern table: a symbol payload is an index into it. Pair slots in
 * these objects are exact GC roots. Caps match the image that used
 * to own the arrays. */

enum {
    AURA_RT_TY_CLOSURE = 1u,
    AURA_RT_TY_CELL = 2u,
    AURA_RT_TY_VECTOR = 3u,
    AURA_RT_CLOS_CAP = 4096u,
    AURA_RT_ENV_CAP = 32u,
    AURA_RT_CELL_CAP = 4096u,
    AURA_RT_VEC_CAP = 256u,
    AURA_RT_VEC_LEN = 64u,
    AURA_RT_FLOAT_CAP = 4096u
};

typedef struct AuraRtClos {
    uint32_t func;
    uint32_t env_n;
    int64_t env[AURA_RT_ENV_CAP];
} AuraRtClos;

typedef struct AuraRtVec {
    int64_t item[AURA_RT_VEC_LEN];
    uint32_t len;
} AuraRtVec;

static AuraRtClos g_clos[AURA_RT_CLOS_CAP];
static uint32_t g_clos_n;
static int64_t g_cells[AURA_RT_CELL_CAP];
static uint32_t g_cell_n;
static AuraRtVec g_vecs[AURA_RT_VEC_CAP];
static uint32_t g_vec_n;
static double g_floats[AURA_RT_FLOAT_CAP];
static uint32_t g_float_n;
static const char* const* g_lits;
static uint32_t g_lit_n;

static int64_t aura_rt_obj_ref(uint32_t ty, uint32_t idx) {
    return (int64_t)((((uint64_t)idx) << 6) | (((uint64_t)ty) << 2) | 1ull);
}

static int aura_rt_obj_is(int64_t val, uint32_t ty) {
    return (val & 3) == 1 && ((((uint64_t)val) >> 2) & 15u) == ty;
}

static uint32_t aura_rt_obj_idx(int64_t val) { return (uint32_t)(((uint64_t)val) >> 6); }

void aura_rt_set_literals(const char* const* lits, uint32_t n) {
    g_lits = lits;
    g_lit_n = n;
}

const char* aura_rt_lit_at(uint64_t idx) {
    if (g_lits == 0 || idx >= g_lit_n)
        return 0;
    return g_lits[idx];
}

int64_t aura_rt_string_ref(uint32_t idx) {
    if (g_lits == 0 || idx >= g_lit_n)
        return AURA_V_VOID;
    return AURA_MAKE_STRING(idx);
}

int64_t aura_rt_symbol_ref(uint32_t idx) {
    if (g_lits == 0 || idx >= g_lit_n)
        return AURA_V_VOID;
    return AURA_MAKE_SYMBOL(idx);
}

int64_t aura_rt_box_f64_bits(uint64_t bits) {
    double val;
    uint64_t got;
    uint32_t idx;
    memcpy(&val, &bits, sizeof val);
    for (idx = 0; idx < g_float_n; ++idx) {
        memcpy(&got, &g_floats[idx], sizeof got);
        if (got == bits)
            return AURA_MAKE_FLOAT(idx);
    }
    if (g_float_n >= AURA_RT_FLOAT_CAP)
        return AURA_V_VOID;
    g_floats[g_float_n] = val;
    return AURA_MAKE_FLOAT(g_float_n++);
}

int64_t aura_rt_box_f64(double val) {
    uint64_t bits = 0;
    memcpy(&bits, &val, sizeof bits);
    return aura_rt_box_f64_bits(bits);
}

double aura_rt_float_of(int64_t val) {
    uint64_t idx;
    if (!AURA_IS_FLOAT(val))
        return 0.0;
    idx = AURA_IMM_PAYLOAD(val);
    if (idx >= g_float_n)
        return 0.0;
    return g_floats[idx];
}

int aura_rt_closure_new(uint32_t func, uint32_t env_n, int64_t* out) {
    uint32_t slot;
    if (out == 0 || g_clos_n >= AURA_RT_CLOS_CAP)
        return -1;
    if (env_n > AURA_RT_ENV_CAP)
        env_n = AURA_RT_ENV_CAP;
    g_clos[g_clos_n].func = func;
    g_clos[g_clos_n].env_n = env_n;
    for (slot = 0; slot < AURA_RT_ENV_CAP; ++slot)
        g_clos[g_clos_n].env[slot] = AURA_V_VOID;
    *out = aura_rt_obj_ref(AURA_RT_TY_CLOSURE, g_clos_n);
    g_clos_n++;
    return 0;
}

void aura_rt_closure_capture(int64_t clos, uint32_t env_idx, int64_t val) {
    uint32_t idx;
    if (!aura_rt_obj_is(clos, AURA_RT_TY_CLOSURE))
        return;
    idx = aura_rt_obj_idx(clos);
    if (idx >= g_clos_n || env_idx >= AURA_RT_ENV_CAP)
        return;
    g_clos[idx].env[env_idx] = val;
    if (env_idx + 1u > g_clos[idx].env_n)
        g_clos[idx].env_n = env_idx + 1u;
}

int aura_rt_closure_open(int64_t clos, uint32_t* func, int64_t** env, uint32_t* env_n) {
    uint32_t idx;
    if (func == 0 || env == 0 || env_n == 0 || !aura_rt_obj_is(clos, AURA_RT_TY_CLOSURE))
        return -1;
    idx = aura_rt_obj_idx(clos);
    if (idx >= g_clos_n)
        return -1;
    *func = g_clos[idx].func;
    *env = g_clos[idx].env;
    *env_n = g_clos[idx].env_n;
    return 0;
}

int aura_rt_cell_new(int64_t* out) {
    if (out == 0 || g_cell_n >= AURA_RT_CELL_CAP)
        return -1;
    g_cells[g_cell_n] = AURA_V_VOID;
    *out = aura_rt_obj_ref(AURA_RT_TY_CELL, g_cell_n);
    g_cell_n++;
    return 0;
}

void aura_rt_cell_set(int64_t cell, int64_t val) {
    uint32_t idx;
    if (!aura_rt_obj_is(cell, AURA_RT_TY_CELL))
        return;
    idx = aura_rt_obj_idx(cell);
    if (idx < g_cell_n)
        g_cells[idx] = val;
}

int aura_rt_cell_get(int64_t cell, int64_t* out) {
    uint32_t idx;
    if (out == 0 || !aura_rt_obj_is(cell, AURA_RT_TY_CELL))
        return -1;
    idx = aura_rt_obj_idx(cell);
    if (idx >= g_cell_n)
        return -1;
    *out = g_cells[idx];
    return 0;
}

int aura_rt_vec_new(const int64_t* items, uint32_t n, int64_t* out) {
    uint32_t idx;
    if (out == 0 || g_vec_n >= AURA_RT_VEC_CAP)
        return -1;
    if (n > AURA_RT_VEC_LEN)
        n = AURA_RT_VEC_LEN;
    g_vecs[g_vec_n].len = n;
    for (idx = 0; idx < n; ++idx)
        g_vecs[g_vec_n].item[idx] = items == 0 ? AURA_V_VOID : items[idx];
    for (; idx < AURA_RT_VEC_LEN; ++idx)
        g_vecs[g_vec_n].item[idx] = AURA_V_VOID;
    *out = aura_rt_obj_ref(AURA_RT_TY_VECTOR, g_vec_n);
    g_vec_n++;
    return 0;
}

int aura_rt_vec_ref(int64_t vec, int64_t idx_v, int64_t* out) {
    uint32_t vid;
    int64_t idx;
    if (out == 0 || !aura_rt_obj_is(vec, AURA_RT_TY_VECTOR) || (idx_v & 1) != 0)
        return -1;
    vid = aura_rt_obj_idx(vec);
    idx = idx_v >> 1;
    if (vid >= g_vec_n || idx < 0 || (uint32_t)idx >= g_vecs[vid].len)
        return -1;
    *out = g_vecs[vid].item[idx];
    return 0;
}

int aura_rt_vec_set(int64_t vec, int64_t idx_v, int64_t val) {
    uint32_t vid;
    int64_t idx;
    if (!aura_rt_obj_is(vec, AURA_RT_TY_VECTOR) || (idx_v & 1) != 0)
        return -1;
    vid = aura_rt_obj_idx(vec);
    idx = idx_v >> 1;
    if (vid >= g_vec_n || idx < 0 || (uint32_t)idx >= g_vecs[vid].len)
        return -1;
    g_vecs[vid].item[idx] = val;
    return 0;
}

int aura_rt_vec_len(int64_t vec, uint32_t* out) {
    uint32_t vid;
    if (out == 0 || !aura_rt_obj_is(vec, AURA_RT_TY_VECTOR))
        return -1;
    vid = aura_rt_obj_idx(vec);
    if (vid >= g_vec_n)
        return -1;
    *out = g_vecs[vid].len;
    return 0;
}

void aura_rt_visit_owned(aura_rt_slot_fn visit, void* ctx) {
    uint32_t i;
    uint32_t j;
    if (visit == 0)
        return;
    for (i = 0; i < g_clos_n; ++i)
        for (j = 0; j < g_clos[i].env_n && j < AURA_RT_ENV_CAP; ++j)
            visit(&g_clos[i].env[j], ctx);
    for (i = 0; i < g_cell_n; ++i)
        visit(&g_cells[i], ctx);
    for (i = 0; i < g_vec_n; ++i)
        for (j = 0; j < g_vecs[i].len && j < AURA_RT_VEC_LEN; ++j)
            visit(&g_vecs[i].item[j], ctx);
}

void aura_rt_objects_reset(void) {
    g_clos_n = 0;
    g_cell_n = 0;
    g_vec_n = 0;
    g_float_n = 0;
    g_lits = 0;
    g_lit_n = 0;
}
