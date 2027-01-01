#include "aura_rt.h"

#include <stdlib.h>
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
    AURA_RT_ENV_CAP = 32u,
    /* Initial float-pool capacity; the pool grows past it (#5571). */
    AURA_RT_FLOAT_CAP = 4096u,
    /* Issue #5737: precise object layout tag for O(1) NoPointers root skip. */
    AURA_RT_LAYOUT_NO_PTR = 0u,
    AURA_RT_LAYOUT_MIXED = 1u
};

static int aura_rt_val_is_no_ptr(int64_t v) {
    if ((v & 1) == 0)
        return 1; /* fixnum */
    if ((v & 3) == 3)
        return 1; /* specials, interned symbols, float/string pool imms */
    return 0;     /* Ref (pair/closure/cell/vec/hash/...) */
}

typedef struct AuraRtClos {
    uint32_t func;
    uint32_t env_n;
    int64_t env[AURA_RT_ENV_CAP];
} AuraRtClos;

/* Issue #5809: the items are allocated for the vector's actual length.
 * A fixed 64-slot array capped every AOT vector at 64 elements: make-vector
 * rejected longer input and list->vector/vector-copy truncated it. The
 * vector TABLE still reallocs (refs are indices), so the per-vector item
 * storage is kept out of line and its address stays stable. */
/* AuraRtVec is declared in aura_rt.h for inline AOT fast paths. */

/* Issue #5689: the closure/cell/vector tables used to be fixed arrays
 * (4096/4096/256) with no reclaim, so a long-running AOT image failed with
 * a bare "runtime error" once a let-heavy loop crossed the cap. They now
 * grow on demand; refs are indices, so a realloc is safe. */
static AuraRtClos* g_clos;
static uint32_t g_clos_n;
static uint32_t g_clos_cap;
static int64_t* g_cells;
static uint32_t g_cell_n;
static uint32_t g_cell_cap;
typedef struct {
    int64_t* item;
    uint32_t len;
    uint8_t layout;
} VecLayoutCheck;
_Static_assert(sizeof(VecLayoutCheck) == sizeof(AuraRtVec), "AuraRtVec layout mismatch");
AuraRtVec* aura_rt_vecs;
#define g_vecs aura_rt_vecs
uint32_t aura_rt_vec_count;
static uint32_t g_vec_cap;
/* Issue #6140: optional host barrier hook for reference writes. */
aura_rt_write_barrier_fn aura_rt_write_barrier_hook;
static void* g_write_barrier_ctx;

void aura_rt_set_write_barrier(aura_rt_write_barrier_fn fn, void* ctx) {
    aura_rt_write_barrier_hook = fn;
    g_write_barrier_ctx = ctx;
}

static void aura_rt_write_barrier(int64_t old_val, int64_t new_val) {
    if (aura_rt_write_barrier_hook != 0)
        aura_rt_write_barrier_hook(old_val, new_val, g_write_barrier_ctx);
}

static int aura_rt_clos_reserve(uint32_t need) {
    uint32_t cap;
    AuraRtClos* grown;
    if (need <= g_clos_cap)
        return 0;
    cap = g_clos_cap == 0 ? 64u : g_clos_cap;
    while (cap < need)
        cap *= 2u;
    grown = (AuraRtClos*)realloc(g_clos, (size_t)cap * sizeof *grown);
    if (grown == 0)
        return -1;
    g_clos = grown;
    g_clos_cap = cap;
    return 0;
}

static int aura_rt_cell_reserve(uint32_t need) {
    uint32_t cap;
    int64_t* grown;
    if (need <= g_cell_cap)
        return 0;
    cap = g_cell_cap == 0 ? 64u : g_cell_cap;
    while (cap < need)
        cap *= 2u;
    grown = (int64_t*)realloc(g_cells, (size_t)cap * sizeof *grown);
    if (grown == 0)
        return -1;
    g_cells = grown;
    g_cell_cap = cap;
    return 0;
}

static int aura_rt_vec_reserve(uint32_t need) {
    uint32_t cap;
    AuraRtVec* grown;
    if (need <= g_vec_cap)
        return 0;
    cap = g_vec_cap == 0 ? 64u : g_vec_cap;
    while (cap < need)
        cap *= 2u;
    grown = (AuraRtVec*)realloc(aura_rt_vecs, (size_t)cap * sizeof *grown);
    if (grown == 0)
        return -1;
    aura_rt_vecs = grown;
    g_vec_cap = cap;
    return 0;
}
/* Issue #5571: a float loop allocates one distinct accumulator value
 * per iteration; the old fixed 4096-entry pool returned VOID once full,
 * so a >4096-iteration loop failed with "runtime error". The pool now
 * grows, with an open-addressing index so interning stays O(1). */
static double* g_floats;
static uint32_t g_float_n;
static uint32_t g_float_cap;
static uint32_t* g_float_slots; /* idx + 1; 0 = empty */
static uint32_t g_float_slots_cap;

static uint32_t aura_rt_float_hash(uint64_t bits) {
    bits ^= bits >> 33;
    bits *= 0xff51afd7ed558ccdull;
    bits ^= bits >> 33;
    return (uint32_t)bits;
}

static int aura_rt_float_index(uint64_t bits, uint32_t* out) {
    uint32_t mask;
    uint32_t at;
    if (g_float_slots_cap == 0)
        return 0;
    mask = g_float_slots_cap - 1;
    at = aura_rt_float_hash(bits) & mask;
    while (g_float_slots[at] != 0) {
        uint32_t idx = g_float_slots[at] - 1;
        uint64_t got;
        memcpy(&got, &g_floats[idx], sizeof got);
        if (got == bits) {
            *out = idx;
            return 1;
        }
        at = (at + 1) & mask;
    }
    return 0;
}

static int aura_rt_float_reserve(void) {
    if (g_float_slots_cap == 0) {
        uint32_t cap = AURA_RT_FLOAT_CAP;
        /* Keep the load factor <= 1/2: a full table has no empty
         * bucket and a miss would spin forever. */
        uint32_t slots = cap * 2u;
        g_floats = (double*)malloc((size_t)cap * sizeof *g_floats);
        g_float_slots = (uint32_t*)calloc((size_t)slots, sizeof *g_float_slots);
        if (g_floats == 0 || g_float_slots == 0)
            return 0;
        g_float_cap = cap;
        g_float_slots_cap = slots;
        return 1;
    }
    if (g_float_n < g_float_cap)
        return 1;
    {
        uint32_t new_cap = g_float_cap * 2u;
        uint32_t new_slots = new_cap * 2u;
        uint32_t* table = (uint32_t*)calloc((size_t)new_slots, sizeof *table);
        double* grown;
        uint32_t i;
        if (table == 0)
            return 0;
        grown = (double*)realloc(g_floats, (size_t)new_cap * sizeof *grown);
        if (grown == 0) {
            free(table);
            return 0;
        }
        g_floats = grown;
        g_float_cap = new_cap;
        free(g_float_slots);
        g_float_slots = table;
        g_float_slots_cap = new_slots;
        for (i = 0; i < g_float_n; ++i) {
            uint64_t got;
            uint32_t at;
            memcpy(&got, &g_floats[i], sizeof got);
            at = aura_rt_float_hash(got) & (g_float_slots_cap - 1);
            while (g_float_slots[at] != 0)
                at = (at + 1) & (g_float_slots_cap - 1);
            g_float_slots[at] = i + 1;
        }
    }
    return 1;
}
static const char* const* g_lits;
static uint32_t g_lit_n;

static int64_t aura_rt_obj_ref(uint32_t ty, uint32_t idx) {
    return (int64_t)((((uint64_t)idx) << 6) | (((uint64_t)ty) << 2) | 1ull);
}

static int aura_rt_obj_is(int64_t val, uint32_t ty) {
    return (val & 3) == 1 && ((((uint64_t)val) >> 2) & 15u) == ty;
}

static uint32_t aura_rt_obj_idx(int64_t val) {
    return (uint32_t)(((uint64_t)val) >> 6);
}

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
    uint32_t idx;
    uint64_t inline_v = aura_abi_try_inline_float(bits);
    if (inline_v != 0)
        return (int64_t)inline_v;
    if (aura_rt_float_index(bits, &idx))
        return AURA_MAKE_FLOAT(idx);
    if (!aura_rt_float_reserve())
        return AURA_V_VOID;
    memcpy(&val, &bits, sizeof val);
    idx = g_float_n;
    g_floats[idx] = val;
    {
        uint32_t at = aura_rt_float_hash(bits) & (g_float_slots_cap - 1);
        while (g_float_slots[at] != 0)
            at = (at + 1) & (g_float_slots_cap - 1);
        g_float_slots[at] = idx + 1;
    }
    ++g_float_n;
    return AURA_MAKE_FLOAT(idx);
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
    if (!AURA_IS_POOLED_FLOAT(val)) {
        uint64_t bits = aura_abi_inline_float_bits((uint64_t)val);
        double out = 0.0;
        memcpy(&out, &bits, sizeof out);
        return out;
    }
    idx = AURA_IMM_PAYLOAD(val);
    if (idx >= g_float_n)
        return 0.0;
    return g_floats[idx];
}

int aura_rt_closure_new(uint32_t func, uint32_t env_n, int64_t* out) {
    uint32_t slot;
    if (out == 0 || aura_rt_clos_reserve(g_clos_n + 1u) != 0)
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
    aura_rt_write_barrier(g_clos[idx].env[env_idx], val);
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
    if (out == 0 || aura_rt_cell_reserve(g_cell_n + 1u) != 0)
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
    if (idx < g_cell_n) {
        aura_rt_write_barrier(g_cells[idx], val);
        g_cells[idx] = val;
    }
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
    int64_t* cells = 0;
    uint8_t layout = AURA_RT_LAYOUT_NO_PTR;
    if (out == 0 || aura_rt_vec_reserve(aura_rt_vec_count + 1u) != 0)
        return -1;
    if (n != 0u) {
        cells = (int64_t*)malloc((size_t)n * sizeof *cells);
        if (cells == 0)
            return -1;
        for (idx = 0; idx < n; ++idx) {
            int64_t el = items == 0 ? AURA_V_VOID : items[idx];
            cells[idx] = el;
            if (!aura_rt_val_is_no_ptr(el))
                layout = AURA_RT_LAYOUT_MIXED;
        }
    }
    aura_rt_vecs[aura_rt_vec_count].item = cells;
    aura_rt_vecs[aura_rt_vec_count].len = n;
    aura_rt_vecs[aura_rt_vec_count].layout = layout;
    *out = aura_rt_obj_ref(AURA_RT_TY_VECTOR, aura_rt_vec_count);
    aura_rt_vec_count++;
    return 0;
}

int aura_rt_vec_ref(int64_t vec, int64_t idx_v, int64_t* out) {
    uint32_t vid;
    int64_t idx;
    if (out == 0 || !aura_rt_obj_is(vec, AURA_RT_TY_VECTOR) || (idx_v & 1) != 0)
        return -1;
    vid = aura_rt_obj_idx(vec);
    idx = idx_v >> 1;
    if (vid >= aura_rt_vec_count || idx < 0 || (uint32_t)idx >= aura_rt_vecs[vid].len)
        return -1;
    *out = aura_rt_vecs[vid].item[idx];
    return 0;
}

int aura_rt_vec_set(int64_t vec, int64_t idx_v, int64_t val) {
    uint32_t vid;
    int64_t idx;
    if (!aura_rt_obj_is(vec, AURA_RT_TY_VECTOR) || (idx_v & 1) != 0)
        return -1;
    vid = aura_rt_obj_idx(vec);
    idx = idx_v >> 1;
    if (vid >= aura_rt_vec_count || idx < 0 || (uint32_t)idx >= aura_rt_vecs[vid].len)
        return -1;
    aura_rt_write_barrier(aura_rt_vecs[vid].item[idx], val);
    aura_rt_vecs[vid].item[idx] = val;
    if (aura_rt_vecs[vid].layout == AURA_RT_LAYOUT_NO_PTR && !aura_rt_val_is_no_ptr(val))
        aura_rt_vecs[vid].layout = AURA_RT_LAYOUT_MIXED;
    return 0;
}

int aura_rt_vec_len(int64_t vec, uint32_t* out) {
    uint32_t vid;
    if (out == 0 || !aura_rt_obj_is(vec, AURA_RT_TY_VECTOR))
        return -1;
    vid = aura_rt_obj_idx(vec);
    if (vid >= aura_rt_vec_count)
        return -1;
    *out = aura_rt_vecs[vid].len;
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
    for (i = 0; i < aura_rt_vec_count; ++i) {
        if (aura_rt_vecs[i].layout == AURA_RT_LAYOUT_NO_PTR)
            continue;
        for (j = 0; j < g_vecs[i].len; ++j)
            visit(&aura_rt_vecs[i].item[j], ctx);
    }
}

void aura_rt_objects_reset(void) {
    uint32_t i;
    for (i = 0; i < aura_rt_vec_count; ++i)
        free(aura_rt_vecs[i].item);
    g_clos_n = 0;
    g_cell_n = 0;
    aura_rt_vec_count = 0;
    g_float_n = 0;
    free(g_floats);
    free(g_float_slots);
    g_floats = 0;
    g_float_slots = 0;
    g_float_cap = 0;
    g_float_slots_cap = 0;
    g_lits = 0;
    g_lit_n = 0;
}
