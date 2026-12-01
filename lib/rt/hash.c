#include "aura_rt.h"

#include <stdlib.h>
#include <string.h>

/* Open addressing. A grow allocates a new block, rehashes the live
 * keys, and frees the old block (#5519). Empty and tomb states live
 * beside the key so every int64 bit pattern is a legal key. */

enum { AURA_RT_EMPTY = 0, AURA_RT_LIVE = 1, AURA_RT_TOMB = 2 };

typedef struct AuraRtSlot {
    int64_t key;
    int64_t val;
    uint8_t state;
} AuraRtSlot;

typedef struct AuraRtHash {
    AuraRtSlot* slots;
    uint32_t cap;
    uint32_t live;
    uint32_t used;
    uint64_t (*hash_fn)(int64_t key, void* ctx);
    int (*same_fn)(int64_t left, int64_t right, void* ctx);
    void* ctx;
} AuraRtHash;

static AuraRtHash* g_tables;
static uint32_t g_table_n;
static uint32_t g_freed_blocks;

static AuraRtHash* aura_rt_table(uint32_t id) {
    if (id >= g_table_n)
        return 0;
    return &g_tables[id];
}

static int aura_rt_probe(const AuraRtHash* tab, int64_t key, int inserting) {
    uint64_t hash;
    uint32_t step;
    int tomb = -1;
    if (tab->cap == 0 || tab->hash_fn == 0 || tab->same_fn == 0)
        return -1;
    hash = tab->hash_fn(key, tab->ctx);
    for (step = 0; step < tab->cap; ++step) {
        uint32_t idx = (uint32_t)((hash + step) & (uint64_t)(tab->cap - 1u));
        uint8_t state = tab->slots[idx].state;
        if (state == AURA_RT_EMPTY)
            return inserting && tomb >= 0 ? tomb : (int)idx;
        if (state == AURA_RT_TOMB) {
            if (tomb < 0)
                tomb = (int)idx;
            continue;
        }
        if (tab->same_fn(tab->slots[idx].key, key, tab->ctx))
            return (int)idx;
    }
    return inserting ? tomb : -1;
}

static int aura_rt_place(AuraRtHash* tab, int64_t key, int64_t val) {
    int slot = aura_rt_probe(tab, key, 1);
    if (slot < 0)
        return -1;
    if (tab->slots[slot].state != AURA_RT_LIVE) {
        if (tab->slots[slot].state == AURA_RT_EMPTY)
            tab->used++;
        tab->slots[slot].state = AURA_RT_LIVE;
        tab->live++;
    }
    tab->slots[slot].key = key;
    tab->slots[slot].val = val;
    return 0;
}

static int aura_rt_grow(AuraRtHash* tab) {
    uint32_t next = tab->cap == 0u ? 8u : tab->cap * 2u;
    uint32_t idx;
    AuraRtSlot* fresh = (AuraRtSlot*)calloc(next, sizeof *fresh);
    AuraRtHash scratch;
    if (fresh == 0)
        return -1;
    scratch = *tab;
    scratch.slots = fresh;
    scratch.cap = next;
    scratch.live = 0;
    scratch.used = 0;
    for (idx = 0; tab->slots != 0 && idx < tab->cap; ++idx) {
        if (tab->slots[idx].state != AURA_RT_LIVE)
            continue;
        if (aura_rt_place(&scratch, tab->slots[idx].key, tab->slots[idx].val) != 0) {
            free(fresh);
            return -1;
        }
    }
    if (tab->slots != 0) {
        free(tab->slots);
        g_freed_blocks++;
    }
    tab->slots = scratch.slots;
    tab->cap = scratch.cap;
    tab->live = scratch.live;
    tab->used = scratch.used;
    return 0;
}

uint32_t aura_rt_hash_new(uint64_t (*hash_fn)(int64_t key, void* ctx),
                          int (*same_fn)(int64_t left, int64_t right, void* ctx), void* ctx) {
    AuraRtHash* grown;
    if (hash_fn == 0 || same_fn == 0)
        return UINT32_MAX;
    grown = (AuraRtHash*)realloc(g_tables, (size_t)(g_table_n + 1u) * sizeof *g_tables);
    if (grown == 0)
        return UINT32_MAX;
    g_tables = grown;
    memset(&g_tables[g_table_n], 0, sizeof g_tables[g_table_n]);
    g_tables[g_table_n].hash_fn = hash_fn;
    g_tables[g_table_n].same_fn = same_fn;
    g_tables[g_table_n].ctx = ctx;
    return g_table_n++;
}

int aura_rt_hash_set(uint32_t id, int64_t key, int64_t val) {
    AuraRtHash* tab = aura_rt_table(id);
    if (tab == 0)
        return -1;
    if (tab->cap == 0u || tab->used * 2u >= tab->cap) {
        if (aura_rt_grow(tab) != 0)
            return -1;
    }
    return aura_rt_place(tab, key, val);
}

int aura_rt_hash_ref(uint32_t id, int64_t key, int64_t* out) {
    AuraRtHash* tab = aura_rt_table(id);
    int slot;
    if (tab == 0 || out == 0)
        return -1;
    slot = aura_rt_probe(tab, key, 0);
    if (slot < 0 || tab->slots[slot].state != AURA_RT_LIVE)
        return -1;
    *out = tab->slots[slot].val;
    return 0;
}

int aura_rt_hash_del(uint32_t id, int64_t key) {
    AuraRtHash* tab = aura_rt_table(id);
    int slot;
    if (tab == 0)
        return -1;
    slot = aura_rt_probe(tab, key, 0);
    if (slot < 0 || tab->slots[slot].state != AURA_RT_LIVE)
        return 0;
    tab->slots[slot].state = AURA_RT_TOMB;
    tab->live--;
    return 0;
}

uint32_t aura_rt_hash_freed_blocks(void) { return g_freed_blocks; }

int aura_rt_hash_len(uint32_t id, uint32_t* out) {
    AuraRtHash* tab = aura_rt_table(id);
    if (tab == 0 || out == 0)
        return -1;
    *out = tab->live;
    return 0;
}

uint32_t aura_rt_hash_clone(uint32_t id) {
    AuraRtHash* src = aura_rt_table(id);
    uint64_t (*hash_fn)(int64_t key, void* ctx);
    int (*same_fn)(int64_t left, int64_t right, void* ctx);
    void* ctx;
    uint32_t nid;
    uint32_t idx;
    if (src == 0 || src->hash_fn == 0 || src->same_fn == 0)
        return UINT32_MAX;
    hash_fn = src->hash_fn;
    same_fn = src->same_fn;
    ctx = src->ctx;
    nid = aura_rt_hash_new(hash_fn, same_fn, ctx);
    if (nid == UINT32_MAX)
        return UINT32_MAX;
    src = aura_rt_table(id);
    if (src == 0 || src->slots == 0)
        return nid;
    for (idx = 0; idx < src->cap; ++idx) {
        int64_t key;
        int64_t val;
        if (src->slots[idx].state != AURA_RT_LIVE)
            continue;
        key = src->slots[idx].key;
        val = src->slots[idx].val;
        if (aura_rt_hash_set(nid, key, val) != 0)
            return UINT32_MAX;
        src = aura_rt_table(id);
        if (src == 0)
            return UINT32_MAX;
    }
    return nid;
}

void aura_rt_hash_each_id(uint32_t id, void (*fn)(int64_t key, int64_t val, void* ctx), void* ctx) {
    AuraRtHash* tab = aura_rt_table(id);
    uint32_t idx;
    if (fn == 0 || tab == 0 || tab->slots == 0)
        return;
    for (idx = 0; idx < tab->cap; ++idx) {
        if (tab->slots[idx].state != AURA_RT_LIVE)
            continue;
        fn(tab->slots[idx].key, tab->slots[idx].val, ctx);
    }
}

void aura_rt_hash_each(void (*fn)(int64_t* slot, void* ctx), void* ctx) {
    uint32_t table;
    uint32_t idx;
    if (fn == 0)
        return;
    for (table = 0; table < g_table_n; ++table) {
        AuraRtHash* tab = &g_tables[table];
        if (tab->slots == 0)
            continue;
        for (idx = 0; idx < tab->cap; ++idx) {
            if (tab->slots[idx].state != AURA_RT_LIVE)
                continue;
            fn(&tab->slots[idx].key, ctx);
            fn(&tab->slots[idx].val, ctx);
        }
    }
}

static int aura_rt_rehash_one(AuraRtHash* tab) {
    AuraRtSlot* fresh;
    AuraRtHash scratch;
    uint32_t idx;
    if (tab->cap == 0)
        return 0;
    fresh = (AuraRtSlot*)calloc(tab->cap, sizeof *fresh);
    if (fresh == 0)
        return -1;
    scratch = *tab;
    scratch.slots = fresh;
    scratch.live = 0;
    scratch.used = 0;
    for (idx = 0; tab->slots != 0 && idx < tab->cap; ++idx) {
        if (tab->slots[idx].state != AURA_RT_LIVE)
            continue;
        if (aura_rt_place(&scratch, tab->slots[idx].key, tab->slots[idx].val) != 0) {
            free(fresh);
            return -1;
        }
    }
    if (tab->slots != 0) {
        free(tab->slots);
        g_freed_blocks++;
    }
    tab->slots = scratch.slots;
    tab->live = scratch.live;
    tab->used = scratch.used;
    return 0;
}

void aura_rt_hash_rehash_all(void) {
    uint32_t idx;
    for (idx = 0; idx < g_table_n; ++idx)
        (void)aura_rt_rehash_one(&g_tables[idx]);
}

void aura_rt_hash_reset(void) {
    uint32_t idx;
    for (idx = 0; idx < g_table_n; ++idx)
        free(g_tables[idx].slots);
    free(g_tables);
    g_tables = 0;
    g_table_n = 0;
    g_freed_blocks = 0;
}
