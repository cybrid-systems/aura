#include "aura_rt.h"

#include <stdlib.h>
#include <string.h>

/* Exact-root mark-compact for pairs (#5554). A ref's index is the only
 * location of a pair, so compaction rewrites slots, not raw C locals.
 * Closure, cell, and vector slots live in this library. The image
 * reports the slots it still owns. */

enum { AURA_RT_PAIR_TYPE = 0u, AURA_RT_FIRST_CAP = 1024u };

typedef struct AuraRtPair {
    int64_t car;
    int64_t cdr;
} AuraRtPair;

typedef struct AuraRtTrace {
    unsigned char* mark;
    uint32_t* stack;
    uint32_t sp;
    uint32_t n;
} AuraRtTrace;

typedef struct AuraRtRewrite {
    const uint32_t* fwd;
    uint32_t n;
} AuraRtRewrite;

static AuraRtPair* g_pairs;
static uint32_t g_pair_n;
static uint32_t g_pair_cap;
static unsigned char* g_mark;
static uint32_t* g_stack;
static uint32_t* g_fwd;
static uint32_t g_aux_cap;
static AuraRtFrame* g_frame;
static aura_rt_root_fn g_roots;
static void* g_root_ctx;
static int64_t g_temp[8];
static uint32_t g_temp_n;
static int g_stress;
static int g_inited;
static int g_collecting;
static uint32_t g_defer; /* #5841: aura_rt_gc_defer depth */
static uint32_t g_limit = 1u << 22;
static uint32_t g_collections;

static int aura_rt_is_pair(int64_t val) {
    return (val & 3) == 1 && ((((uint64_t)val) >> 2) & 15u) == AURA_RT_PAIR_TYPE;
}

static uint32_t aura_rt_pair_index(int64_t val) {
    return (uint32_t)(((uint64_t)val) >> 6);
}

static int64_t aura_rt_make_pair_ref(uint32_t idx) {
    return ((int64_t)idx << 6) | 1;
}

static void aura_rt_init(void) {
    const char* text;
    char* end = 0;
    unsigned long parsed;
    if (g_inited)
        return;
    g_inited = 1;
    text = getenv("AURA_RT_GC_STRESS");
    if (text != 0 && text[0] == '1' && text[1] == 0)
        g_stress = 1;
    text = getenv("AURA_RT_HEAP_PAIRS");
    if (text == 0 || text[0] == 0)
        return;
    parsed = strtoul(text, &end, 10);
    if (end != text && end != 0 && *end == 0 && parsed <= 0xfffffffful)
        g_limit = (uint32_t)parsed;
}

void aura_rt_gc_set_stress(int on) {
    g_inited = 1;
    g_stress = on ? 1 : 0;
}

void aura_rt_gc_set_limit(uint32_t pairs) {
    g_inited = 1;
    g_limit = pairs;
}

void aura_rt_frame_push(AuraRtFrame* frame, int64_t* slots, uint32_t n) {
    if (frame == 0)
        return;
    frame->prev = g_frame;
    frame->n = n;
    frame->slots = slots;
    g_frame = frame;
}

void aura_rt_frame_pop(AuraRtFrame* frame) {
    if (frame != 0 && g_frame == frame) {
        g_frame = frame->prev;
        frame->slots = 0;
        frame->n = 0;
    }
}

void aura_rt_set_roots(aura_rt_root_fn fn, void* root_ctx) {
    g_roots = fn;
    g_root_ctx = root_ctx;
}

static void aura_rt_push_pair(AuraRtTrace* trace, int64_t val) {
    uint32_t idx;
    if (!aura_rt_is_pair(val))
        return;
    idx = aura_rt_pair_index(val);
    if (idx >= trace->n || trace->mark[idx] != 0)
        return;
    trace->mark[idx] = 1;
    trace->stack[trace->sp++] = idx;
}

static void aura_rt_mark_slot(int64_t* slot, void* ctx) {
    if (slot != 0)
        aura_rt_push_pair((AuraRtTrace*)ctx, *slot);
}

static int64_t aura_rt_rewrite(int64_t val, const AuraRtRewrite* map) {
    uint32_t idx;
    if (!aura_rt_is_pair(val))
        return val;
    idx = aura_rt_pair_index(val);
    if (idx >= map->n || map->fwd[idx] == UINT32_MAX)
        return AURA_V_VOID;
    return aura_rt_make_pair_ref(map->fwd[idx]);
}

static void aura_rt_rewrite_slot(int64_t* slot, void* ctx) {
    if (slot != 0)
        *slot = aura_rt_rewrite(*slot, (const AuraRtRewrite*)ctx);
}

static int aura_rt_ensure_aux(uint32_t cap) {
    unsigned char* mark;
    uint32_t* stack;
    uint32_t* fwd;
    if (cap <= g_aux_cap)
        return 1;
    mark = (unsigned char*)realloc(g_mark, cap);
    if (mark == 0)
        return 0;
    g_mark = mark;
    stack = (uint32_t*)realloc(g_stack, (size_t)cap * sizeof *stack);
    if (stack == 0)
        return 0;
    g_stack = stack;
    fwd = (uint32_t*)realloc(g_fwd, (size_t)cap * sizeof *fwd);
    if (fwd == 0)
        return 0;
    g_fwd = fwd;
    g_aux_cap = cap;
    return 1;
}

static int aura_rt_grow_pairs(void) {
    uint32_t next;
    AuraRtPair* fresh;
    if (g_pair_cap >= g_limit)
        return 0;
    if (g_pair_cap == 0u)
        next = AURA_RT_FIRST_CAP;
    else if (g_pair_cap > g_limit / 2u)
        next = g_limit;
    else
        next = g_pair_cap * 2u;
    if (next > g_limit)
        next = g_limit;
    if (next <= g_pair_cap)
        return 0;
    fresh = (AuraRtPair*)realloc(g_pairs, (size_t)next * sizeof *fresh);
    if (fresh == 0)
        return 0;
    g_pairs = fresh;
    g_pair_cap = next;
    return aura_rt_ensure_aux(next);
}

static void aura_rt_collect(void) {
    AuraRtTrace trace;
    AuraRtRewrite map;
    AuraRtFrame* frame;
    uint32_t idx;
    uint32_t old_n;
    uint32_t dest;
    if (g_collecting || g_defer != 0u || g_pair_n == 0u)
        return;
    if (!aura_rt_ensure_aux(g_pair_cap == 0u ? 1u : g_pair_cap))
        return;
    g_collecting = 1;
    old_n = g_pair_n;
    memset(g_mark, 0, old_n);
    trace.mark = g_mark;
    trace.stack = g_stack;
    trace.sp = 0;
    trace.n = old_n;
    for (frame = g_frame; frame != 0; frame = frame->prev) {
        if (frame->slots == 0)
            continue;
        for (idx = 0; idx < frame->n; ++idx)
            aura_rt_push_pair(&trace, frame->slots[idx]);
    }
    for (idx = 0; idx < g_temp_n && idx < 8u; ++idx)
        aura_rt_push_pair(&trace, g_temp[idx]);
    aura_rt_visit_owned(aura_rt_mark_slot, &trace);
    if (g_roots != 0)
        g_roots(aura_rt_mark_slot, &trace, g_root_ctx);
    aura_rt_hash_each(aura_rt_mark_slot, &trace);
    aura_rt_prim_trace(aura_rt_mark_slot, &trace);
    while (trace.sp > 0u) {
        uint32_t pair = trace.stack[--trace.sp];
        aura_rt_push_pair(&trace, g_pairs[pair].car);
        aura_rt_push_pair(&trace, g_pairs[pair].cdr);
    }
    dest = 0;
    for (idx = 0; idx < old_n; ++idx) {
        if (g_mark[idx] == 0) {
            g_fwd[idx] = UINT32_MAX;
            continue;
        }
        g_fwd[idx] = dest;
        if (dest != idx)
            g_pairs[dest] = g_pairs[idx];
        dest++;
    }
    g_pair_n = dest;
    map.fwd = g_fwd;
    map.n = old_n;
    for (idx = 0; idx < dest; ++idx) {
        g_pairs[idx].car = aura_rt_rewrite(g_pairs[idx].car, &map);
        g_pairs[idx].cdr = aura_rt_rewrite(g_pairs[idx].cdr, &map);
    }
    for (frame = g_frame; frame != 0; frame = frame->prev) {
        if (frame->slots == 0)
            continue;
        for (idx = 0; idx < frame->n; ++idx)
            frame->slots[idx] = aura_rt_rewrite(frame->slots[idx], &map);
    }
    for (idx = 0; idx < g_temp_n && idx < 8u; ++idx)
        g_temp[idx] = aura_rt_rewrite(g_temp[idx], &map);
    aura_rt_visit_owned(aura_rt_rewrite_slot, &map);
    if (g_roots != 0)
        g_roots(aura_rt_rewrite_slot, &map, g_root_ctx);
    aura_rt_hash_each(aura_rt_rewrite_slot, &map);
    aura_rt_prim_trace(aura_rt_rewrite_slot, &map);
    aura_rt_hash_rehash_all();
    g_collections++;
    g_collecting = 0;
}

void aura_rt_gc_collect(void) {
    aura_rt_init();
    aura_rt_collect();
}

void aura_rt_gc_safepoint(void) {
    aura_rt_gc_collect();
}

uint32_t aura_rt_gc_collections(void) {
    return g_collections;
}

uint32_t aura_rt_pair_count(void) {
    return g_pair_n;
}

int aura_rt_car(int64_t pair, int64_t* out) {
    uint32_t idx;
    if (out == 0 || !aura_rt_is_pair(pair))
        return -1;
    idx = aura_rt_pair_index(pair);
    if (idx >= g_pair_n)
        return -1;
    *out = g_pairs[idx].car;
    return 0;
}

int aura_rt_cdr(int64_t pair, int64_t* out) {
    uint32_t idx;
    if (out == 0 || !aura_rt_is_pair(pair))
        return -1;
    idx = aura_rt_pair_index(pair);
    if (idx >= g_pair_n)
        return -1;
    *out = g_pairs[idx].cdr;
    return 0;
}

int aura_rt_set_car(int64_t pair, int64_t car) {
    uint32_t idx;
    if (!aura_rt_is_pair(pair))
        return -1;
    idx = aura_rt_pair_index(pair);
    if (idx >= g_pair_n)
        return -1;
    g_pairs[idx].car = car;
    return 0;
}

int aura_rt_set_cdr(int64_t pair, int64_t cdr) {
    uint32_t idx;
    if (!aura_rt_is_pair(pair))
        return -1;
    idx = aura_rt_pair_index(pair);
    if (idx >= g_pair_n)
        return -1;
    g_pairs[idx].cdr = cdr;
    return 0;
}

void aura_rt_gc_defer(int on) {
    if (on)
        ++g_defer;
    else if (g_defer != 0u)
        --g_defer;
}

int aura_rt_cons(int64_t car, int64_t cdr, int64_t* out) {
    if (out == 0)
        return -1;
    aura_rt_init();
    if (g_temp_n + 2u > 8u)
        return -1;
    g_temp[g_temp_n++] = car;
    g_temp[g_temp_n++] = cdr;
    if (g_stress || g_pair_cap == 0u || g_pair_n >= g_pair_cap)
        aura_rt_collect();
    car = g_temp[g_temp_n - 2u];
    cdr = g_temp[g_temp_n - 1u];
    if (g_pair_n >= g_pair_cap && !aura_rt_grow_pairs()) {
        g_temp_n -= 2u;
        return -1;
    }
    g_pairs[g_pair_n].car = car;
    g_pairs[g_pair_n].cdr = cdr;
    *out = aura_rt_make_pair_ref(g_pair_n);
    g_pair_n++;
    g_temp_n -= 2u;
    return 0;
}

void aura_rt_reset(void) {
    aura_rt_hash_reset();
    free(g_pairs);
    free(g_mark);
    free(g_stack);
    free(g_fwd);
    g_pairs = 0;
    g_mark = 0;
    g_stack = 0;
    g_fwd = 0;
    g_pair_n = 0;
    g_pair_cap = 0;
    g_aux_cap = 0;
    g_frame = 0;
    g_temp_n = 0;
    g_collections = 0;
    g_collecting = 0;
    aura_rt_objects_reset();
    aura_rt_prim_reset();
}
