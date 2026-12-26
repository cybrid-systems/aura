/* lib/rt/hot_prims_core.c — Issue #5723: Aho-Corasick & f32/f64 batch top-k core
 *
 * Strict C17 (-std=c17 -pedantic -Wall -Werror) with runtime AVX2+FMA dispatch
 * on x86_64 and portable unrolled scalar fallbacks.
 */
#include "hot_prims_core.h"
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define AURA_HOT_HAVE_X86_SIMD 1
#else
#define AURA_HOT_HAVE_X86_SIMD 0
#endif
#if defined(__aarch64__) && (defined(__GNUC__) || defined(__clang__))
#include <arm_neon.h>
#define AURA_HOT_HAVE_ARM64_NEON 1
#else
#define AURA_HOT_HAVE_ARM64_NEON 0
#endif
/* ── Portable 32-byte aligned allocation (C17 strict) ──────────── */
static void* aura_aligned_alloc32(size_t bytes) {
    size_t total;
    void* raw;
    uintptr_t addr;
    uintptr_t aligned;
    if (bytes == 0)
        bytes = 32;
    total = bytes + 32u + sizeof(void*);
    if (total < bytes)
        return NULL;
    raw = malloc(total);
    if (!raw)
        return NULL;
    addr = (uintptr_t)raw + sizeof(void*);
    aligned = (addr + 31u) & ~(uintptr_t)31u;
    ((void**)aligned)[-1] = raw;
    return (void*)aligned;
}
static void aura_aligned_free32(void* ptr) {
    if (!ptr)
        return;
    free(((void**)ptr)[-1]);
}
/* ── Tiny spinlock for handle registry mutations ───────────────── */
static void spin_lock(atomic_flag* lk) {
    while (atomic_flag_test_and_set_explicit(lk, memory_order_acquire)) {
    }
}
static void spin_unlock(atomic_flag* lk) {
    atomic_flag_clear_explicit(lk, memory_order_release);
}
/* ════════════════════════════════════════════════════════════════
 * PART 1: Aho-Corasick Multi-Pattern Matcher (UTF-8 codepoints)
 * ════════════════════════════════════════════════════════════════ */
#define AC_NONE 0xFFFFFFFFu
enum {
    AC_HASH_THRESHOLD = 8u,
    AC_INIT_CAP = 128u,
};
typedef struct AcEdge {
    uint32_t cp;
    uint32_t next;
} AcEdge;
typedef struct AcOut {
    int32_t pat_id;
    uint32_t next_out;
} AcOut;
typedef struct AcNode {
    uint32_t edge_off;  /* offset in edges[] (linear) or hash_edges[] (hashed) */
    uint32_t edge_meta; /* if is_hash==0: deg; if is_hash==1: mask (cap-1) */
    uint32_t fail;
    uint32_t dict_link;
    uint32_t out_head;
    uint8_t is_hash;
    uint8_t has_any_out; /* 1 if out_head != AC_NONE || dict_link != 0 */
    uint16_t pad_;
} AcNode;
typedef struct AcAutomaton {
    atomic_uint refcnt;
    uint32_t flags;
    size_t pattern_count;
    uint32_t node_count;
    uint32_t root_ascii[128];
    AcNode* nodes;
    AcEdge* edges;
    AcEdge* hash_edges;
    AcOut* outs;
    uint32_t* pat_lens;
} AcAutomaton;
static inline uint32_t ac_fold_cp(uint32_t cp, uint32_t flags) {
    if ((flags & AURA_AC_FLAG_FULLWIDTH) != 0u) {
        if (cp == 0x3000u)
            cp = 0x0020u;
        else if (cp >= 0xFF01u && cp <= 0xFF5Eu)
            cp -= 0xFEE0u;
    }
    if ((flags & AURA_AC_FLAG_CASE_FOLD) != 0u) {
        if (cp >= 'A' && cp <= 'Z')
            cp += 32u;
        else if ((cp >= 0x00C0u && cp <= 0x00D6u) || (cp >= 0x00D8u && cp <= 0x00DEu))
            cp += 32u;
        else if (cp >= 0x0391u && cp <= 0x03ABu && cp != 0x03A2u)
            cp += 32u;
        else if (cp >= 0x0410u && cp <= 0x042Fu)
            cp += 32u;
    }
    return cp;
}
static inline uint32_t ac_decode_utf8(const unsigned char* s, size_t len, size_t* io_pos) {
    size_t i = *io_pos;
    unsigned char b0 = s[i];
    if (b0 < 0x80u) {
        *io_pos = i + 1u;
        return (uint32_t)b0;
    }
    if ((b0 & 0xE0u) == 0xC0u && i + 1u < len && (s[i + 1u] & 0xC0u) == 0x80u) {
        uint32_t cp = ((uint32_t)(b0 & 0x1Fu) << 6) | (uint32_t)(s[i + 1u] & 0x3Fu);
        *io_pos = i + 2u;
        return cp;
    }
    if ((b0 & 0xF0u) == 0xE0u && i + 2u < len && (s[i + 1u] & 0xC0u) == 0x80u &&
        (s[i + 2u] & 0xC0u) == 0x80u) {
        uint32_t cp = ((uint32_t)(b0 & 0x0Fu) << 12) | ((uint32_t)(s[i + 1u] & 0x3Fu) << 6) |
                      (uint32_t)(s[i + 2u] & 0x3Fu);
        *io_pos = i + 3u;
        return cp;
    }
    if ((b0 & 0xF8u) == 0xF0u && i + 3u < len && (s[i + 1u] & 0xC0u) == 0x80u &&
        (s[i + 2u] & 0xC0u) == 0x80u && (s[i + 3u] & 0xC0u) == 0x80u) {
        uint32_t cp = ((uint32_t)(b0 & 0x07u) << 18) | ((uint32_t)(s[i + 1u] & 0x3Fu) << 12) |
                      ((uint32_t)(s[i + 2u] & 0x3Fu) << 6) | (uint32_t)(s[i + 3u] & 0x3Fu);
        *io_pos = i + 4u;
        return cp;
    }
    *io_pos = i + 1u;
    return 0xFFFDu;
}
/* Builder-only flat pools */
typedef struct AcBuildNode {
    uint32_t edge_head;
    uint32_t edge_count;
    uint32_t out_head;
    uint32_t fail;
    uint32_t dict_link;
} AcBuildNode;
typedef struct AcBuildEdge {
    uint32_t cp;
    uint32_t child;
    uint32_t next_edge;
} AcBuildEdge;
typedef struct AcBuildHashSlot {
    uint32_t cp;
    uint32_t child;
} AcBuildHashSlot;
static inline uint32_t ac_hash_cp(uint32_t cp) {
    return (cp * 2654435761u) ^ (cp >> 16);
}
static void ac_destroy(AcAutomaton* ac) {
    if (!ac)
        return;
    free(ac->nodes);
    free(ac->edges);
    free(ac->hash_edges);
    free(ac->outs);
    free(ac->pat_lens);
    free(ac);
}
static inline uint32_t ac_goto_frozen(const AcAutomaton* ac, uint32_t state, uint32_t cp) {
    if (state == 0u && cp < 128u)
        return ac->root_ascii[cp];
    const AcNode* nd = &ac->nodes[state];
    if (nd->is_hash) {
        const uint32_t mask = nd->edge_meta;
        const AcEdge* tbl = ac->hash_edges + nd->edge_off;
        uint32_t idx = ac_hash_cp(cp) & mask;
        for (;;) {
            uint32_t k = tbl[idx].cp;
            if (k == cp)
                return tbl[idx].next;
            if (k == AC_NONE)
                return AC_NONE;
            idx = (idx + 1u) & mask;
        }
    } else {
        const AcEdge* e = ac->edges + nd->edge_off;
        const uint32_t deg = nd->edge_meta;
        for (uint32_t i = 0; i < deg; ++i) {
            if (e[i].cp == cp)
                return e[i].next;
        }
        return AC_NONE;
    }
}
/* Global handle table for Aho-Corasick automata */
static atomic_flag g_ac_lock = ATOMIC_FLAG_INIT;
static AcAutomaton** g_ac_slots = NULL;
static size_t g_ac_cap = 0;
static size_t g_ac_count = 0;
static AcAutomaton* ac_retain_handle(int64_t handle) {
    AcAutomaton* ac = NULL;
    if (handle <= 0)
        return NULL;
    spin_lock(&g_ac_lock);
    if ((size_t)handle <= g_ac_count) {
        ac = g_ac_slots[(size_t)handle - 1u];
        if (ac)
            atomic_fetch_add_explicit(&ac->refcnt, 1u, memory_order_relaxed);
    }
    spin_unlock(&g_ac_lock);
    return ac;
}
static void ac_unpin(AcAutomaton* ac) {
    if (ac && atomic_fetch_sub_explicit(&ac->refcnt, 1u, memory_order_acq_rel) == 1u)
        ac_destroy(ac);
}
int64_t aura_ac_build(const char* const* patterns, const size_t* lens, size_t n, uint32_t flags) {
    size_t est_nodes = n * 4u + 64u;
    size_t bnode_cap = est_nodes;
    size_t bedge_cap = est_nodes;
    size_t bout_cap = n + 16u;
    AcBuildNode* bnodes = (AcBuildNode*)malloc(bnode_cap * sizeof(AcBuildNode));
    AcBuildEdge* bedges = (AcBuildEdge*)malloc(bedge_cap * sizeof(AcBuildEdge));
    AcOut* bouts = (AcOut*)malloc(bout_cap * sizeof(AcOut));
    uint32_t* pat_lens = (uint32_t*)calloc(n > 0 ? n : 1u, sizeof(uint32_t));
    /* Fast root build hash table so building 10k+ CJK/ASCII patterns is O(1) at root */
    size_t rhash_cap = 16384u;
    AcBuildHashSlot* rhash = (AcBuildHashSlot*)malloc(rhash_cap * sizeof(AcBuildHashSlot));
    size_t rhash_used = 0;
    uint32_t bnode_n = 1u;
    uint32_t bedge_n = 0u;
    uint32_t bout_n = 0u;
    AcAutomaton* ac = NULL;
    uint32_t* bfs_q = NULL;
    int64_t handle = 0;
    if (!bnodes || !bedges || !bouts || !pat_lens || !rhash)
        goto oom;
    bnodes[0].edge_head = AC_NONE;
    bnodes[0].edge_count = 0u;
    bnodes[0].out_head = AC_NONE;
    bnodes[0].fail = 0u;
    bnodes[0].dict_link = 0u;
    for (size_t i = 0; i < rhash_cap; ++i) {
        rhash[i].cp = AC_NONE;
        rhash[i].child = AC_NONE;
    }
    /* 1. Insert all patterns into flat trie */
    for (size_t p = 0; p < n; ++p) {
        const unsigned char* s = (const unsigned char*)(patterns ? patterns[p] : NULL);
        const size_t slen = (lens && s) ? lens[p] : 0u;
        size_t pos = 0u;
        uint32_t cur = 0u;
        uint32_t cp_len = 0u;
        if (slen == 0u)
            continue;
        while (pos < slen) {
            uint32_t cp = ac_decode_utf8(s, slen, &pos);
            if (flags != 0u)
                cp = ac_fold_cp(cp, flags);
            uint32_t nxt = AC_NONE;
            if (cur == 0u) {
                uint32_t mask = (uint32_t)(rhash_cap - 1u);
                uint32_t h = ac_hash_cp(cp) & mask;
                for (;;) {
                    if (rhash[h].cp == cp) {
                        nxt = rhash[h].child;
                        break;
                    }
                    if (rhash[h].cp == AC_NONE)
                        break;
                    h = (h + 1u) & mask;
                }
            } else {
                for (uint32_t ei = bnodes[cur].edge_head; ei != AC_NONE;
                     ei = bedges[ei].next_edge) {
                    if (bedges[ei].cp == cp) {
                        nxt = bedges[ei].child;
                        break;
                    }
                }
            }
            if (nxt == AC_NONE) {
                if (bnode_n >= bnode_cap) {
                    size_t nc = bnode_cap * 2u;
                    AcBuildNode* tmp = (AcBuildNode*)realloc(bnodes, nc * sizeof(AcBuildNode));
                    if (!tmp)
                        goto oom;
                    bnodes = tmp;
                    bnode_cap = nc;
                }
                if (bedge_n >= bedge_cap) {
                    size_t nc = bedge_cap * 2u;
                    AcBuildEdge* tmp = (AcBuildEdge*)realloc(bedges, nc * sizeof(AcBuildEdge));
                    if (!tmp)
                        goto oom;
                    bedges = tmp;
                    bedge_cap = nc;
                }
                nxt = bnode_n++;
                bnodes[nxt].edge_head = AC_NONE;
                bnodes[nxt].edge_count = 0u;
                bnodes[nxt].out_head = AC_NONE;
                bnodes[nxt].fail = 0u;
                bnodes[nxt].dict_link = 0u;
                bedges[bedge_n].cp = cp;
                bedges[bedge_n].child = nxt;
                bedges[bedge_n].next_edge = bnodes[cur].edge_head;
                bnodes[cur].edge_head = bedge_n++;
                bnodes[cur].edge_count++;
                if (cur == 0u) {
                    if ((rhash_used + 1u) * 2u >= rhash_cap) {
                        size_t nc = rhash_cap * 2u;
                        AcBuildHashSlot* nt =
                            (AcBuildHashSlot*)malloc(nc * sizeof(AcBuildHashSlot));
                        if (!nt)
                            goto oom;
                        for (size_t i = 0; i < nc; ++i) {
                            nt[i].cp = AC_NONE;
                            nt[i].child = AC_NONE;
                        }
                        uint32_t nmask = (uint32_t)(nc - 1u);
                        for (size_t i = 0; i < rhash_cap; ++i) {
                            if (rhash[i].cp != AC_NONE) {
                                uint32_t idx = ac_hash_cp(rhash[i].cp) & nmask;
                                while (nt[idx].cp != AC_NONE)
                                    idx = (idx + 1u) & nmask;
                                nt[idx] = rhash[i];
                            }
                        }
                        free(rhash);
                        rhash = nt;
                        rhash_cap = nc;
                    }
                    uint32_t mask = (uint32_t)(rhash_cap - 1u);
                    uint32_t h = ac_hash_cp(cp) & mask;
                    while (rhash[h].cp != AC_NONE)
                        h = (h + 1u) & mask;
                    rhash[h].cp = cp;
                    rhash[h].child = nxt;
                    rhash_used++;
                }
            }
            cur = nxt;
            cp_len++;
        }
        pat_lens[p] = cp_len;
        if (bout_n >= bout_cap) {
            size_t nc = bout_cap * 2u;
            AcOut* tmp = (AcOut*)realloc(bouts, nc * sizeof(AcOut));
            if (!tmp)
                goto oom;
            bouts = tmp;
            bout_cap = nc;
        }
        bouts[bout_n].pat_id = (int32_t)p;
        bouts[bout_n].next_out = bnodes[cur].out_head;
        bnodes[cur].out_head = bout_n++;
    }
    /* Reverse each node's out_head linked list so duplicate patterns emit in ascending pat_id order
     */
    for (uint32_t u = 0; u < bnode_n; ++u) {
        uint32_t prev = AC_NONE;
        uint32_t cur = bnodes[u].out_head;
        while (cur != AC_NONE) {
            uint32_t nxt = bouts[cur].next_out;
            bouts[cur].next_out = prev;
            prev = cur;
            cur = nxt;
        }
        bnodes[u].out_head = prev;
    }
    /* 2. Freeze edges into flat linear + open-addressed hash tables */
    size_t total_lin = 0u;
    size_t total_hash = 0u;
    for (uint32_t u = 0; u < bnode_n; ++u) {
        uint32_t deg = bnodes[u].edge_count;
        if (deg > AC_HASH_THRESHOLD) {
            size_t cap = 16u;
            while (cap < (size_t)deg * 2u)
                cap *= 2u;
            total_hash += cap;
        } else {
            total_lin += deg;
        }
    }
    ac = (AcAutomaton*)calloc(1u, sizeof(AcAutomaton));
    if (!ac)
        goto oom;
    atomic_init(&ac->refcnt, 1u);
    ac->flags = flags;
    ac->pattern_count = n;
    ac->node_count = bnode_n;
    ac->nodes = (AcNode*)calloc(bnode_n, sizeof(AcNode));
    ac->edges = (AcEdge*)malloc((total_lin > 0u ? total_lin : 1u) * sizeof(AcEdge));
    ac->hash_edges = (AcEdge*)malloc((total_hash > 0u ? total_hash : 1u) * sizeof(AcEdge));
    ac->outs = bouts; /* transfer ownership */
    bouts = NULL;
    ac->pat_lens = pat_lens; /* transfer ownership */
    pat_lens = NULL;
    if (!ac->nodes || !ac->edges || !ac->hash_edges)
        goto oom;
    for (uint32_t c = 0; c < 128u; ++c)
        ac->root_ascii[c] = 0u;
    size_t lin_pos = 0u;
    size_t hash_pos = 0u;
    for (uint32_t u = 0; u < bnode_n; ++u) {
        uint32_t deg = bnodes[u].edge_count;
        AcNode* dst = &ac->nodes[u];
        dst->out_head = bnodes[u].out_head;
        dst->fail = 0u;
        dst->dict_link = 0u;
        if (deg > AC_HASH_THRESHOLD) {
            size_t cap = 16u;
            while (cap < (size_t)deg * 2u)
                cap *= 2u;
            uint32_t mask = (uint32_t)(cap - 1u);
            dst->is_hash = 1u;
            dst->edge_off = (uint32_t)hash_pos;
            dst->edge_meta = mask;
            AcEdge* tbl = ac->hash_edges + hash_pos;
            for (size_t k = 0; k < cap; ++k) {
                tbl[k].cp = AC_NONE;
                tbl[k].next = AC_NONE;
            }
            for (uint32_t ei = bnodes[u].edge_head; ei != AC_NONE; ei = bedges[ei].next_edge) {
                uint32_t cp = bedges[ei].cp;
                uint32_t child = bedges[ei].child;
                if (u == 0u && cp < 128u)
                    ac->root_ascii[cp] = child;
                uint32_t idx = ac_hash_cp(cp) & mask;
                while (tbl[idx].cp != AC_NONE)
                    idx = (idx + 1u) & mask;
                tbl[idx].cp = cp;
                tbl[idx].next = child;
            }
            hash_pos += cap;
        } else {
            dst->is_hash = 0u;
            dst->edge_off = (uint32_t)lin_pos;
            dst->edge_meta = deg;
            for (uint32_t ei = bnodes[u].edge_head; ei != AC_NONE; ei = bedges[ei].next_edge) {
                uint32_t cp = bedges[ei].cp;
                uint32_t child = bedges[ei].child;
                if (u == 0u && cp < 128u)
                    ac->root_ascii[cp] = child;
                ac->edges[lin_pos].cp = cp;
                ac->edges[lin_pos].next = child;
                lin_pos++;
            }
        }
    }
    /* 3. BFS to compute failure links & dictionary suffix links */
    bfs_q = (uint32_t*)malloc(bnode_n * sizeof(uint32_t));
    if (!bfs_q)
        goto oom;
    uint32_t qh = 0u;
    uint32_t qt = 0u;
    for (uint32_t ei = bnodes[0].edge_head; ei != AC_NONE; ei = bedges[ei].next_edge) {
        uint32_t ch = bedges[ei].child;
        ac->nodes[ch].fail = 0u;
        ac->nodes[ch].dict_link = 0u;
        ac->nodes[ch].has_any_out = (ac->nodes[ch].out_head != AC_NONE) ? 1u : 0u;
        bfs_q[qt++] = ch;
    }
    while (qh < qt) {
        uint32_t u = bfs_q[qh++];
        for (uint32_t ei = bnodes[u].edge_head; ei != AC_NONE; ei = bedges[ei].next_edge) {
            uint32_t cp = bedges[ei].cp;
            uint32_t v = bedges[ei].child;
            uint32_t f = ac->nodes[u].fail;
            while (f != 0u) {
                uint32_t nxt = ac_goto_frozen(ac, f, cp);
                if (nxt != AC_NONE) {
                    f = nxt;
                    goto found_fail;
                }
                f = ac->nodes[f].fail;
            }
            {
                uint32_t r = ac_goto_frozen(ac, 0u, cp);
                f = (r != AC_NONE) ? r : 0u;
            }
        found_fail:
            ac->nodes[v].fail = f;
            ac->nodes[v].dict_link =
                (ac->nodes[f].out_head != AC_NONE) ? f : ac->nodes[f].dict_link;
            ac->nodes[v].has_any_out =
                (ac->nodes[v].out_head != AC_NONE || ac->nodes[v].dict_link != 0u) ? 1u : 0u;
            bfs_q[qt++] = v;
        }
    }
    free(bfs_q);
    free(bnodes);
    free(bedges);
    free(rhash);
    /* Register handle */
    spin_lock(&g_ac_lock);
    if (g_ac_count >= g_ac_cap) {
        size_t nc = g_ac_cap == 0u ? AC_INIT_CAP : g_ac_cap * 2u;
        AcAutomaton** nt = (AcAutomaton**)realloc(g_ac_slots, nc * sizeof(AcAutomaton*));
        if (!nt) {
            spin_unlock(&g_ac_lock);
            ac_destroy(ac);
            return 0;
        }
        g_ac_slots = nt;
        g_ac_cap = nc;
    }
    g_ac_slots[g_ac_count++] = ac;
    handle = (int64_t)g_ac_count;
    spin_unlock(&g_ac_lock);
    return handle;
oom:
    free(bfs_q);
    free(bnodes);
    free(bedges);
    free(bouts);
    free(pat_lens);
    free(rhash);
    ac_destroy(ac);
    return 0;
}
int aura_ac_find_all(int64_t handle, const char* text, size_t text_len, AuraAcMatch** out_matches,
                     size_t* out_count) {
    if (!out_matches || !out_count)
        return -1;
    *out_matches = NULL;
    *out_count = 0u;
    AcAutomaton* ac = ac_retain_handle(handle);
    if (!ac)
        return -1;
    size_t mcap = 0u;
    size_t mlen = 0u;
    AuraAcMatch* mbuf = NULL;
    const unsigned char* s = (const unsigned char*)text;
    const uint32_t flags = ac->flags;
    size_t pos = 0u;
    uint32_t state = 0u;
    int64_t cp_idx = 0;
    while (pos < text_len) {
        uint32_t cp = ac_decode_utf8(s, text_len, &pos);
        if (flags != 0u)
            cp = ac_fold_cp(cp, flags);
        if (state == 0u && cp < 128u) {
            state = ac->root_ascii[cp];
        } else {
            for (;;) {
                uint32_t nxt = ac_goto_frozen(ac, state, cp);
                if (nxt != AC_NONE) {
                    state = nxt;
                    break;
                }
                if (state == 0u)
                    break;
                state = ac->nodes[state].fail;
            }
        }
        if (ac->nodes[state].has_any_out) {
            uint32_t u = state;
            int64_t end_cp = cp_idx + 1;
            while (u != 0u) {
                for (uint32_t oi = ac->nodes[u].out_head; oi != AC_NONE;
                     oi = ac->outs[oi].next_out) {
                    int32_t pid = ac->outs[oi].pat_id;
                    if (mlen >= mcap) {
                        size_t nc = mcap == 0u ? 32u : mcap * 2u;
                        AuraAcMatch* tmp = (AuraAcMatch*)realloc(mbuf, nc * sizeof(AuraAcMatch));
                        if (!tmp) {
                            free(mbuf);
                            ac_unpin(ac);
                            return -1;
                        }
                        mbuf = tmp;
                        mcap = nc;
                    }
                    mbuf[mlen].pos = end_cp - (int64_t)ac->pat_lens[pid];
                    mbuf[mlen].pat_id = (int64_t)pid;
                    mlen++;
                }
                u = ac->nodes[u].dict_link;
            }
        }
        cp_idx++;
    }
    ac_unpin(ac);
    *out_matches = mbuf;
    *out_count = mlen;
    return 0;
}
void aura_ac_free_matches(AuraAcMatch* matches) {
    free(matches);
}
int64_t aura_ac_pattern_count(int64_t handle) {
    AcAutomaton* ac = ac_retain_handle(handle);
    if (!ac)
        return -1;
    int64_t cnt = (int64_t)ac->pattern_count;
    ac_unpin(ac);
    return cnt;
}
int aura_ac_release(int64_t handle) {
    AcAutomaton* ac = NULL;
    if (handle <= 0)
        return 0;
    spin_lock(&g_ac_lock);
    if ((size_t)handle <= g_ac_count) {
        ac = g_ac_slots[(size_t)handle - 1u];
        g_ac_slots[(size_t)handle - 1u] = NULL;
    }
    spin_unlock(&g_ac_lock);
    if (!ac)
        return 0;
    ac_unpin(ac);
    return 1;
}
/* ════════════════════════════════════════════════════════════════
 * PART 2: Packed f32/f64 Vectors, Matrices & Batch Top-K Search
 * ════════════════════════════════════════════════════════════════ */
typedef struct VecBuf {
    atomic_uint refcnt;
    int dtype; /* AURA_VEC_F32 or AURA_VEC_F64 */
    size_t rows;
    size_t dim;
    float* f32;
    double* f64;
    double* inv_norms; /* 1.0 / L2_norm(row), or 0.0 if zero vector */
} VecBuf;
static void vec_destroy(VecBuf* vb) {
    if (!vb)
        return;
    aura_aligned_free32(vb->f32);
    aura_aligned_free32(vb->f64);
    free(vb->inv_norms);
    free(vb);
}
static atomic_flag g_vec_lock = ATOMIC_FLAG_INIT;
static VecBuf** g_vec_slots = NULL;
static size_t g_vec_cap = 0;
static size_t g_vec_count = 0;
static VecBuf* vec_retain_handle(int64_t handle) {
    VecBuf* vb = NULL;
    if (handle <= 0)
        return NULL;
    spin_lock(&g_vec_lock);
    if ((size_t)handle <= g_vec_count) {
        vb = g_vec_slots[(size_t)handle - 1u];
        if (vb)
            atomic_fetch_add_explicit(&vb->refcnt, 1u, memory_order_relaxed);
    }
    spin_unlock(&g_vec_lock);
    return vb;
}
static void vec_unpin(VecBuf* vb) {
    if (vb && atomic_fetch_sub_explicit(&vb->refcnt, 1u, memory_order_acq_rel) == 1u)
        vec_destroy(vb);
}
static int64_t vec_register(VecBuf* vb) {
    int64_t handle = 0;
    spin_lock(&g_vec_lock);
    if (g_vec_count >= g_vec_cap) {
        size_t nc = g_vec_cap == 0u ? 64u : g_vec_cap * 2u;
        VecBuf** nt = (VecBuf**)realloc(g_vec_slots, nc * sizeof(VecBuf*));
        if (!nt) {
            spin_unlock(&g_vec_lock);
            vec_destroy(vb);
            return 0;
        }
        g_vec_slots = nt;
        g_vec_cap = nc;
    }
    g_vec_slots[g_vec_count++] = vb;
    handle = (int64_t)g_vec_count;
    spin_unlock(&g_vec_lock);
    return handle;
}
/* ── SIMD / Scalar inner-loop distance kernels ─────────────────── */
#if AURA_HOT_HAVE_X86_SIMD
static atomic_int g_avx2_cached = -1;
static int has_avx2_fma(void) {
    int v = atomic_load_explicit(&g_avx2_cached, memory_order_relaxed);
    if (v >= 0)
        return v;
    v = (__builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma")) ? 1 : 0;
    atomic_store_explicit(&g_avx2_cached, v, memory_order_relaxed);
    return v;
}
__attribute__((target("avx2,fma"))) static float dot_f32_avx2(const float* a, const float* b,
                                                              size_t n) {
    __m256 s0 = _mm256_setzero_ps();
    __m256 s1 = _mm256_setzero_ps();
    __m256 s2 = _mm256_setzero_ps();
    __m256 s3 = _mm256_setzero_ps();
    size_t i = 0u;
    for (; i + 32u <= n; i += 32u) {
        s0 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i), _mm256_loadu_ps(b + i), s0);
        s1 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i + 8u), _mm256_loadu_ps(b + i + 8u), s1);
        s2 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i + 16u), _mm256_loadu_ps(b + i + 16u), s2);
        s3 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i + 24u), _mm256_loadu_ps(b + i + 24u), s3);
    }
    for (; i + 8u <= n; i += 8u)
        s0 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i), _mm256_loadu_ps(b + i), s0);
    s0 = _mm256_add_ps(_mm256_add_ps(s0, s1), _mm256_add_ps(s2, s3));
    __m128 lo = _mm256_castps256_ps128(s0);
    __m128 hi = _mm256_extractf128_ps(s0, 1);
    __m128 sum = _mm_add_ps(lo, hi);
    sum = _mm_hadd_ps(sum, sum);
    sum = _mm_hadd_ps(sum, sum);
    float acc = _mm_cvtss_f32(sum);
    for (; i < n; ++i)
        acc += a[i] * b[i];
    return acc;
}
__attribute__((target("avx2,fma"))) static float l2sq_f32_avx2(const float* a, const float* b,
                                                               size_t n) {
    __m256 s0 = _mm256_setzero_ps();
    __m256 s1 = _mm256_setzero_ps();
    __m256 s2 = _mm256_setzero_ps();
    __m256 s3 = _mm256_setzero_ps();
    size_t i = 0u;
    for (; i + 32u <= n; i += 32u) {
        __m256 d0 = _mm256_sub_ps(_mm256_loadu_ps(a + i), _mm256_loadu_ps(b + i));
        __m256 d1 = _mm256_sub_ps(_mm256_loadu_ps(a + i + 8u), _mm256_loadu_ps(b + i + 8u));
        __m256 d2 = _mm256_sub_ps(_mm256_loadu_ps(a + i + 16u), _mm256_loadu_ps(b + i + 16u));
        __m256 d3 = _mm256_sub_ps(_mm256_loadu_ps(a + i + 24u), _mm256_loadu_ps(b + i + 24u));
        s0 = _mm256_fmadd_ps(d0, d0, s0);
        s1 = _mm256_fmadd_ps(d1, d1, s1);
        s2 = _mm256_fmadd_ps(d2, d2, s2);
        s3 = _mm256_fmadd_ps(d3, d3, s3);
    }
    for (; i + 8u <= n; i += 8u) {
        __m256 d0 = _mm256_sub_ps(_mm256_loadu_ps(a + i), _mm256_loadu_ps(b + i));
        s0 = _mm256_fmadd_ps(d0, d0, s0);
    }
    s0 = _mm256_add_ps(_mm256_add_ps(s0, s1), _mm256_add_ps(s2, s3));
    __m128 lo = _mm256_castps256_ps128(s0);
    __m128 hi = _mm256_extractf128_ps(s0, 1);
    __m128 sum = _mm_add_ps(lo, hi);
    sum = _mm_hadd_ps(sum, sum);
    sum = _mm_hadd_ps(sum, sum);
    float acc = _mm_cvtss_f32(sum);
    for (; i < n; ++i) {
        float d = a[i] - b[i];
        acc += d * d;
    }
    return acc;
}
__attribute__((target("avx2,fma"))) static double dot_f64_avx2(const double* a, const double* b,
                                                               size_t n) {
    __m256d s0 = _mm256_setzero_pd();
    __m256d s1 = _mm256_setzero_pd();
    __m256d s2 = _mm256_setzero_pd();
    __m256d s3 = _mm256_setzero_pd();
    size_t i = 0u;
    for (; i + 16u <= n; i += 16u) {
        s0 = _mm256_fmadd_pd(_mm256_loadu_pd(a + i), _mm256_loadu_pd(b + i), s0);
        s1 = _mm256_fmadd_pd(_mm256_loadu_pd(a + i + 4u), _mm256_loadu_pd(b + i + 4u), s1);
        s2 = _mm256_fmadd_pd(_mm256_loadu_pd(a + i + 8u), _mm256_loadu_pd(b + i + 8u), s2);
        s3 = _mm256_fmadd_pd(_mm256_loadu_pd(a + i + 12u), _mm256_loadu_pd(b + i + 12u), s3);
    }
    for (; i + 4u <= n; i += 4u)
        s0 = _mm256_fmadd_pd(_mm256_loadu_pd(a + i), _mm256_loadu_pd(b + i), s0);
    s0 = _mm256_add_pd(_mm256_add_pd(s0, s1), _mm256_add_pd(s2, s3));
    __m128d lo = _mm256_castpd256_pd128(s0);
    __m128d hi = _mm256_extractf128_pd(s0, 1);
    __m128d sum = _mm_add_pd(lo, hi);
    sum = _mm_hadd_pd(sum, sum);
    double acc = _mm_cvtsd_f64(sum);
    for (; i < n; ++i)
        acc += a[i] * b[i];
    return acc;
}
__attribute__((target("avx2,fma"))) static double l2sq_f64_avx2(const double* a, const double* b,
                                                                size_t n) {
    __m256d s0 = _mm256_setzero_pd();
    __m256d s1 = _mm256_setzero_pd();
    __m256d s2 = _mm256_setzero_pd();
    __m256d s3 = _mm256_setzero_pd();
    size_t i = 0u;
    for (; i + 16u <= n; i += 16u) {
        __m256d d0 = _mm256_sub_pd(_mm256_loadu_pd(a + i), _mm256_loadu_pd(b + i));
        __m256d d1 = _mm256_sub_pd(_mm256_loadu_pd(a + i + 4u), _mm256_loadu_pd(b + i + 4u));
        __m256d d2 = _mm256_sub_pd(_mm256_loadu_pd(a + i + 8u), _mm256_loadu_pd(b + i + 8u));
        __m256d d3 = _mm256_sub_pd(_mm256_loadu_pd(a + i + 12u), _mm256_loadu_pd(b + i + 12u));
        s0 = _mm256_fmadd_pd(d0, d0, s0);
        s1 = _mm256_fmadd_pd(d1, d1, s1);
        s2 = _mm256_fmadd_pd(d2, d2, s2);
        s3 = _mm256_fmadd_pd(d3, d3, s3);
    }
    for (; i + 4u <= n; i += 4u) {
        __m256d d0 = _mm256_sub_pd(_mm256_loadu_pd(a + i), _mm256_loadu_pd(b + i));
        s0 = _mm256_fmadd_pd(d0, d0, s0);
    }
    s0 = _mm256_add_pd(_mm256_add_pd(s0, s1), _mm256_add_pd(s2, s3));
    __m128d lo = _mm256_castpd256_pd128(s0);
    __m128d hi = _mm256_extractf128_pd(s0, 1);
    __m128d sum = _mm_add_pd(lo, hi);
    sum = _mm_hadd_pd(sum, sum);
    double acc = _mm_cvtsd_f64(sum);
    for (; i < n; ++i) {
        double d = a[i] - b[i];
        acc += d * d;
    }
    return acc;
}
__attribute__((target("avx2,fma"))) static double cosine_f64_avx2(const double* a, const double* b,
                                                                  size_t n) {
    __m256d d0 = _mm256_setzero_pd();
    __m256d d1 = _mm256_setzero_pd();
    __m256d na0 = _mm256_setzero_pd();
    __m256d na1 = _mm256_setzero_pd();
    __m256d nb0 = _mm256_setzero_pd();
    __m256d nb1 = _mm256_setzero_pd();
    size_t i = 0u;
    for (; i + 8u <= n; i += 8u) {
        __m256d va0 = _mm256_loadu_pd(a + i);
        __m256d vb0 = _mm256_loadu_pd(b + i);
        __m256d va1 = _mm256_loadu_pd(a + i + 4u);
        __m256d vb1 = _mm256_loadu_pd(b + i + 4u);
        d0 = _mm256_fmadd_pd(va0, vb0, d0);
        na0 = _mm256_fmadd_pd(va0, va0, na0);
        nb0 = _mm256_fmadd_pd(vb0, vb0, nb0);
        d1 = _mm256_fmadd_pd(va1, vb1, d1);
        na1 = _mm256_fmadd_pd(va1, va1, na1);
        nb1 = _mm256_fmadd_pd(vb1, vb1, nb1);
    }
    for (; i + 4u <= n; i += 4u) {
        __m256d va0 = _mm256_loadu_pd(a + i);
        __m256d vb0 = _mm256_loadu_pd(b + i);
        d0 = _mm256_fmadd_pd(va0, vb0, d0);
        na0 = _mm256_fmadd_pd(va0, va0, na0);
        nb0 = _mm256_fmadd_pd(vb0, vb0, nb0);
    }
    d0 = _mm256_add_pd(d0, d1);
    na0 = _mm256_add_pd(na0, na1);
    nb0 = _mm256_add_pd(nb0, nb1);
    __m128d d_sum = _mm_add_pd(_mm256_castpd256_pd128(d0), _mm256_extractf128_pd(d0, 1));
    __m128d na_sum = _mm_add_pd(_mm256_castpd256_pd128(na0), _mm256_extractf128_pd(na0, 1));
    __m128d nb_sum = _mm_add_pd(_mm256_castpd256_pd128(nb0), _mm256_extractf128_pd(nb0, 1));
    double d = _mm_cvtsd_f64(_mm_hadd_pd(d_sum, d_sum));
    double na = _mm_cvtsd_f64(_mm_hadd_pd(na_sum, na_sum));
    double nb = _mm_cvtsd_f64(_mm_hadd_pd(nb_sum, nb_sum));
    for (; i < n; ++i) {
        double x = a[i];
        double y = b[i];
        d += x * y;
        na += x * x;
        nb += y * y;
    }
    if (na <= 0.0 || nb <= 0.0)
        return 0.0;
    return d / (sqrt(na) * sqrt(nb));
}
#endif /* AURA_HOT_HAVE_X86_SIMD */
static float dot_f32_scalar(const float* a, const float* b, size_t n) {
    float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f, s3 = 0.0f;
    size_t i = 0u;
    for (; i + 4u <= n; i += 4u) {
        s0 += a[i] * b[i];
        s1 += a[i + 1u] * b[i + 1u];
        s2 += a[i + 2u] * b[i + 2u];
        s3 += a[i + 3u] * b[i + 3u];
    }
    float acc = (s0 + s1) + (s2 + s3);
    for (; i < n; ++i)
        acc += a[i] * b[i];
    return acc;
}
static float l2sq_f32_scalar(const float* a, const float* b, size_t n) {
    float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f, s3 = 0.0f;
    size_t i = 0u;
    for (; i + 4u <= n; i += 4u) {
        float d0 = a[i] - b[i];
        float d1 = a[i + 1u] - b[i + 1u];
        float d2 = a[i + 2u] - b[i + 2u];
        float d3 = a[i + 3u] - b[i + 3u];
        s0 += d0 * d0;
        s1 += d1 * d1;
        s2 += d2 * d2;
        s3 += d3 * d3;
    }
    float acc = (s0 + s1) + (s2 + s3);
    for (; i < n; ++i) {
        float d = a[i] - b[i];
        acc += d * d;
    }
    return acc;
}
static double dot_f64_scalar(const double* a, const double* b, size_t n) {
    double s0 = 0.0, s1 = 0.0, s2 = 0.0, s3 = 0.0;
    size_t i = 0u;
    for (; i + 4u <= n; i += 4u) {
        s0 += a[i] * b[i];
        s1 += a[i + 1u] * b[i + 1u];
        s2 += a[i + 2u] * b[i + 2u];
        s3 += a[i + 3u] * b[i + 3u];
    }
    double acc = (s0 + s1) + (s2 + s3);
    for (; i < n; ++i)
        acc += a[i] * b[i];
    return acc;
}
static double l2sq_f64_scalar(const double* a, const double* b, size_t n) {
    double s0 = 0.0, s1 = 0.0, s2 = 0.0, s3 = 0.0;
    size_t i = 0u;
    for (; i + 4u <= n; i += 4u) {
        double d0 = a[i] - b[i];
        double d1 = a[i + 1u] - b[i + 1u];
        double d2 = a[i + 2u] - b[i + 2u];
        double d3 = a[i + 3u] - b[i + 3u];
        s0 += d0 * d0;
        s1 += d1 * d1;
        s2 += d2 * d2;
        s3 += d3 * d3;
    }
    double acc = (s0 + s1) + (s2 + s3);
    for (; i < n; ++i) {
        double d = a[i] - b[i];
        acc += d * d;
    }
    return acc;
}
#if AURA_HOT_HAVE_ARM64_NEON
static double cosine_f64_neon(const double* a, const double* b, size_t n) {
    float64x2_t d0 = vdupq_n_f64(0.0);
    float64x2_t d1 = vdupq_n_f64(0.0);
    float64x2_t na0 = vdupq_n_f64(0.0);
    float64x2_t na1 = vdupq_n_f64(0.0);
    float64x2_t nb0 = vdupq_n_f64(0.0);
    float64x2_t nb1 = vdupq_n_f64(0.0);
    size_t i = 0u;
    for (; i + 4u <= n; i += 4u) {
        float64x2_t va0 = vld1q_f64(a + i);
        float64x2_t vb0 = vld1q_f64(b + i);
        float64x2_t va1 = vld1q_f64(a + i + 2u);
        float64x2_t vb1 = vld1q_f64(b + i + 2u);
        d0 = vfmaq_f64(d0, va0, vb0);
        na0 = vfmaq_f64(na0, va0, va0);
        nb0 = vfmaq_f64(nb0, vb0, vb0);
        d1 = vfmaq_f64(d1, va1, vb1);
        na1 = vfmaq_f64(na1, va1, va1);
        nb1 = vfmaq_f64(nb1, vb1, vb1);
    }
    for (; i + 2u <= n; i += 2u) {
        float64x2_t va0 = vld1q_f64(a + i);
        float64x2_t vb0 = vld1q_f64(b + i);
        d0 = vfmaq_f64(d0, va0, vb0);
        na0 = vfmaq_f64(na0, va0, va0);
        nb0 = vfmaq_f64(nb0, vb0, vb0);
    }
    d0 = vaddq_f64(d0, d1);
    na0 = vaddq_f64(na0, na1);
    nb0 = vaddq_f64(nb0, nb1);
    double d = vaddvq_f64(d0);
    double na = vaddvq_f64(na0);
    double nb = vaddvq_f64(nb0);
    for (; i < n; ++i) {
        double x = a[i];
        double y = b[i];
        d += x * y;
        na += x * x;
        nb += y * y;
    }
    if (na <= 0.0 || nb <= 0.0)
        return 0.0;
    return d / (sqrt(na) * sqrt(nb));
}
#else
static double cosine_f64_scalar(const double* a, const double* b, size_t n) {
    double d0 = 0.0, d1 = 0.0;
    double na0 = 0.0, na1 = 0.0;
    double nb0 = 0.0, nb1 = 0.0;
    size_t i = 0u;
    for (; i + 2u <= n; i += 2u) {
        double x0 = a[i], y0 = b[i];
        double x1 = a[i + 1u], y1 = b[i + 1u];
        d0 += x0 * y0;
        na0 += x0 * x0;
        nb0 += y0 * y0;
        d1 += x1 * y1;
        na1 += x1 * x1;
        nb1 += y1 * y1;
    }
    double d = d0 + d1;
    double na = na0 + na1;
    double nb = nb0 + nb1;
    for (; i < n; ++i) {
        double x = a[i], y = b[i];
        d += x * y;
        na += x * x;
        nb += y * y;
    }
    if (na <= 0.0 || nb <= 0.0)
        return 0.0;
    return d / (sqrt(na) * sqrt(nb));
}
#endif /* AURA_HOT_HAVE_ARM64_NEON */
int64_t aura_vec_pack_f32(const float* data, size_t rows, size_t dim) {
    if (!data || rows == 0u || dim == 0u)
        return 0;
    if (rows > SIZE_MAX / dim)
        return 0;
    size_t total = rows * dim;
    VecBuf* vb = (VecBuf*)calloc(1u, sizeof(VecBuf));
    if (!vb)
        return 0;
    atomic_init(&vb->refcnt, 1u);
    vb->dtype = AURA_VEC_F32;
    vb->rows = rows;
    vb->dim = dim;
    vb->f32 = (float*)aura_aligned_alloc32(total * sizeof(float));
    vb->inv_norms = (double*)malloc(rows * sizeof(double));
    if (!vb->f32 || !vb->inv_norms) {
        vec_destroy(vb);
        return 0;
    }
    memcpy(vb->f32, data, total * sizeof(float));
    for (size_t r = 0u; r < rows; ++r) {
        const float* row = vb->f32 + r * dim;
        double n2 = 0.0;
        for (size_t j = 0u; j < dim; ++j)
            n2 += (double)row[j] * (double)row[j];
        vb->inv_norms[r] = n2 > 0.0 ? (1.0 / sqrt(n2)) : 0.0;
    }
    return vec_register(vb);
}
int64_t aura_vec_pack_f64(const double* data, size_t rows, size_t dim) {
    if (!data || rows == 0u || dim == 0u)
        return 0;
    if (rows > SIZE_MAX / dim)
        return 0;
    size_t total = rows * dim;
    VecBuf* vb = (VecBuf*)calloc(1u, sizeof(VecBuf));
    if (!vb)
        return 0;
    atomic_init(&vb->refcnt, 1u);
    vb->dtype = AURA_VEC_F64;
    vb->rows = rows;
    vb->dim = dim;
    vb->f64 = (double*)aura_aligned_alloc32(total * sizeof(double));
    vb->inv_norms = (double*)malloc(rows * sizeof(double));
    if (!vb->f64 || !vb->inv_norms) {
        vec_destroy(vb);
        return 0;
    }
    memcpy(vb->f64, data, total * sizeof(double));
    for (size_t r = 0u; r < rows; ++r) {
        const double* row = vb->f64 + r * dim;
        double n2 = dot_f64_scalar(row, row, dim);
        vb->inv_norms[r] = n2 > 0.0 ? (1.0 / sqrt(n2)) : 0.0;
    }
    return vec_register(vb);
}
int64_t aura_vec_pack_f32_from_f64(const double* data, size_t rows, size_t dim) {
    if (!data || rows == 0u || dim == 0u)
        return 0;
    if (rows > SIZE_MAX / dim)
        return 0;
    size_t total = rows * dim;
    VecBuf* vb = (VecBuf*)calloc(1u, sizeof(VecBuf));
    if (!vb)
        return 0;
    atomic_init(&vb->refcnt, 1u);
    vb->dtype = AURA_VEC_F32;
    vb->rows = rows;
    vb->dim = dim;
    vb->f32 = (float*)aura_aligned_alloc32(total * sizeof(float));
    vb->inv_norms = (double*)malloc(rows * sizeof(double));
    if (!vb->f32 || !vb->inv_norms) {
        vec_destroy(vb);
        return 0;
    }
    for (size_t r = 0u; r < rows; ++r) {
        const double* src = data + r * dim;
        float* dst = vb->f32 + r * dim;
        double n2 = 0.0;
        for (size_t j = 0u; j < dim; ++j) {
            float v = (float)src[j];
            dst[j] = v;
            n2 += (double)v * (double)v;
        }
        vb->inv_norms[r] = n2 > 0.0 ? (1.0 / sqrt(n2)) : 0.0;
    }
    return vec_register(vb);
}
int aura_vec_info(int64_t handle, int* out_dtype, size_t* out_rows, size_t* out_dim) {
    VecBuf* vb = vec_retain_handle(handle);
    if (!vb)
        return 0;
    if (out_dtype)
        *out_dtype = vb->dtype;
    if (out_rows)
        *out_rows = vb->rows;
    if (out_dim)
        *out_dim = vb->dim;
    vec_unpin(vb);
    return 1;
}
int aura_vec_release(int64_t handle) {
    VecBuf* vb = NULL;
    if (handle <= 0)
        return 0;
    spin_lock(&g_vec_lock);
    if ((size_t)handle <= g_vec_count) {
        vb = g_vec_slots[(size_t)handle - 1u];
        g_vec_slots[(size_t)handle - 1u] = NULL;
    }
    spin_unlock(&g_vec_lock);
    if (!vb)
        return 0;
    vec_unpin(vb);
    return 1;
}
/* ── Top-K binary heap helpers (worst-at-root for O(N log K)) ──── */
static inline int item_is_better(AuraTopKItem a, AuraTopKItem b, int smaller_is_better) {
    if (smaller_is_better) {
        if (a.score != b.score)
            return a.score < b.score;
    } else {
        if (a.score != b.score)
            return a.score > b.score;
    }
    return a.index < b.index;
}
static inline void heap_sift_down(AuraTopKItem* h, size_t n, size_t i, int smaller_is_better) {
    for (;;) {
        size_t l = i * 2u + 1u;
        size_t r = l + 1u;
        size_t worst = i;
        /* Root holds the WORST among the kept top-k so new candidates beat root */
        if (l < n && item_is_better(h[worst], h[l], smaller_is_better))
            worst = l;
        if (r < n && item_is_better(h[worst], h[r], smaller_is_better))
            worst = r;
        if (worst == i)
            break;
        AuraTopKItem tmp = h[i];
        h[i] = h[worst];
        h[worst] = tmp;
        i = worst;
    }
}
static inline void heap_push_candidate(AuraTopKItem* h, size_t* io_len, size_t k, AuraTopKItem cand,
                                       int smaller_is_better) {
    size_t len = *io_len;
    if (len < k) {
        h[len] = cand;
        size_t i = len++;
        *io_len = len;
        while (i > 0u) {
            size_t p = (i - 1u) / 2u;
            if (item_is_better(h[p], h[i], smaller_is_better)) {
                AuraTopKItem tmp = h[p];
                h[p] = h[i];
                h[i] = tmp;
                i = p;
            } else {
                break;
            }
        }
    } else if (item_is_better(cand, h[0], smaller_is_better)) {
        h[0] = cand;
        heap_sift_down(h, k, 0u, smaller_is_better);
    }
}
static void sort_topk_best_first(AuraTopKItem* h, size_t n, int smaller_is_better) {
    /* Insertion sort is optimal for small k and simple/stable for any k */
    for (size_t i = 1u; i < n; ++i) {
        AuraTopKItem key = h[i];
        size_t j = i;
        while (j > 0u && item_is_better(key, h[j - 1u], smaller_is_better)) {
            h[j] = h[j - 1u];
            --j;
        }
        h[j] = key;
    }
}
static int vec_topk_f32_impl(const float* q, double q_inv_norm, const VecBuf* corpus, size_t k,
                             int metric, AuraTopKItem* out_items, size_t* out_count) {
    const size_t rows = corpus->rows;
    const size_t dim = corpus->dim;
    const size_t keep = k < rows ? k : rows;
    if (keep == 0u) {
        *out_count = 0u;
        return 0;
    }
    const int smaller = (metric == AURA_METRIC_L2 || metric == AURA_METRIC_L2_SQ);
#if AURA_HOT_HAVE_X86_SIMD
    const int use_avx2 = has_avx2_fma();
#endif
    size_t hlen = 0u;
    const float* base = corpus->f32;
    const double* invs = corpus->inv_norms;
    if (metric == AURA_METRIC_COSINE) {
        for (size_t r = 0u; r < rows; ++r) {
            const float* row = base + r * dim;
#if AURA_HOT_HAVE_X86_SIMD
            float d = use_avx2 ? dot_f32_avx2(q, row, dim) : dot_f32_scalar(q, row, dim);
#else
            float d = dot_f32_scalar(q, row, dim);
#endif
            double sc =
                (q_inv_norm > 0.0 && invs[r] > 0.0) ? ((double)d * q_inv_norm * invs[r]) : 0.0;
            AuraTopKItem it = {(int64_t)r, sc};
            heap_push_candidate(out_items, &hlen, keep, it, 0);
        }
    } else if (metric == AURA_METRIC_DOT) {
        for (size_t r = 0u; r < rows; ++r) {
            const float* row = base + r * dim;
#if AURA_HOT_HAVE_X86_SIMD
            float d = use_avx2 ? dot_f32_avx2(q, row, dim) : dot_f32_scalar(q, row, dim);
#else
            float d = dot_f32_scalar(q, row, dim);
#endif
            AuraTopKItem it = {(int64_t)r, (double)d};
            heap_push_candidate(out_items, &hlen, keep, it, 0);
        }
    } else {
        for (size_t r = 0u; r < rows; ++r) {
            const float* row = base + r * dim;
#if AURA_HOT_HAVE_X86_SIMD
            float d2 = use_avx2 ? l2sq_f32_avx2(q, row, dim) : l2sq_f32_scalar(q, row, dim);
#else
            float d2 = l2sq_f32_scalar(q, row, dim);
#endif
            if (d2 < 0.0f)
                d2 = 0.0f;
            AuraTopKItem it = {(int64_t)r, (double)d2};
            heap_push_candidate(out_items, &hlen, keep, it, 1);
        }
    }
    sort_topk_best_first(out_items, hlen, smaller);
    if (metric == AURA_METRIC_L2) {
        for (size_t i = 0u; i < hlen; ++i)
            out_items[i].score = sqrt(out_items[i].score);
    }
    *out_count = hlen;
    return 0;
}
static int vec_topk_f64_impl(const double* q, double q_inv_norm, const VecBuf* corpus, size_t k,
                             int metric, AuraTopKItem* out_items, size_t* out_count) {
    const size_t rows = corpus->rows;
    const size_t dim = corpus->dim;
    const size_t keep = k < rows ? k : rows;
    if (keep == 0u) {
        *out_count = 0u;
        return 0;
    }
    const int smaller = (metric == AURA_METRIC_L2 || metric == AURA_METRIC_L2_SQ);
#if AURA_HOT_HAVE_X86_SIMD
    const int use_avx2 = has_avx2_fma();
#endif
    size_t hlen = 0u;
    const double* base = corpus->f64;
    const double* invs = corpus->inv_norms;
    if (metric == AURA_METRIC_COSINE) {
        for (size_t r = 0u; r < rows; ++r) {
            const double* row = base + r * dim;
#if AURA_HOT_HAVE_X86_SIMD
            double d = use_avx2 ? dot_f64_avx2(q, row, dim) : dot_f64_scalar(q, row, dim);
#else
            double d = dot_f64_scalar(q, row, dim);
#endif
            double sc = (q_inv_norm > 0.0 && invs[r] > 0.0) ? (d * q_inv_norm * invs[r]) : 0.0;
            AuraTopKItem it = {(int64_t)r, sc};
            heap_push_candidate(out_items, &hlen, keep, it, 0);
        }
    } else if (metric == AURA_METRIC_DOT) {
        for (size_t r = 0u; r < rows; ++r) {
            const double* row = base + r * dim;
#if AURA_HOT_HAVE_X86_SIMD
            double d = use_avx2 ? dot_f64_avx2(q, row, dim) : dot_f64_scalar(q, row, dim);
#else
            double d = dot_f64_scalar(q, row, dim);
#endif
            AuraTopKItem it = {(int64_t)r, d};
            heap_push_candidate(out_items, &hlen, keep, it, 0);
        }
    } else {
        for (size_t r = 0u; r < rows; ++r) {
            const double* row = base + r * dim;
#if AURA_HOT_HAVE_X86_SIMD
            double d2 = use_avx2 ? l2sq_f64_avx2(q, row, dim) : l2sq_f64_scalar(q, row, dim);
#else
            double d2 = l2sq_f64_scalar(q, row, dim);
#endif
            if (d2 < 0.0)
                d2 = 0.0;
            AuraTopKItem it = {(int64_t)r, d2};
            heap_push_candidate(out_items, &hlen, keep, it, 1);
        }
    }
    sort_topk_best_first(out_items, hlen, smaller);
    if (metric == AURA_METRIC_L2) {
        for (size_t i = 0u; i < hlen; ++i)
            out_items[i].score = sqrt(out_items[i].score);
    }
    *out_count = hlen;
    return 0;
}
int aura_vec_topk_handles(int64_t query_handle, int64_t corpus_handle, size_t k, int metric,
                          AuraTopKItem* out_items, size_t* out_count) {
    if (!out_items || !out_count)
        return -1;
    VecBuf* q = vec_retain_handle(query_handle);
    VecBuf* c = vec_retain_handle(corpus_handle);
    if (!q || !c || q->rows != 1u || q->dim != c->dim) {
        vec_unpin(q);
        vec_unpin(c);
        return -1;
    }
    int rc = -1;
    if (c->dtype == AURA_VEC_F32) {
        if (q->dtype == AURA_VEC_F32) {
            rc = vec_topk_f32_impl(q->f32, q->inv_norms[0], c, k, metric, out_items, out_count);
        } else {
            float* tmp = (float*)malloc(q->dim * sizeof(float));
            if (tmp) {
                double n2 = 0.0;
                for (size_t j = 0u; j < q->dim; ++j) {
                    tmp[j] = (float)q->f64[j];
                    n2 += (double)tmp[j] * (double)tmp[j];
                }
                rc = vec_topk_f32_impl(tmp, n2 > 0.0 ? (1.0 / sqrt(n2)) : 0.0, c, k, metric,
                                       out_items, out_count);
                free(tmp);
            }
        }
    } else {
        if (q->dtype == AURA_VEC_F64) {
            rc = vec_topk_f64_impl(q->f64, q->inv_norms[0], c, k, metric, out_items, out_count);
        } else {
            double* tmp = (double*)malloc(q->dim * sizeof(double));
            if (tmp) {
                double n2 = 0.0;
                for (size_t j = 0u; j < q->dim; ++j) {
                    tmp[j] = (double)q->f32[j];
                    n2 += tmp[j] * tmp[j];
                }
                rc = vec_topk_f64_impl(tmp, n2 > 0.0 ? (1.0 / sqrt(n2)) : 0.0, c, k, metric,
                                       out_items, out_count);
                free(tmp);
            }
        }
    }
    vec_unpin(q);
    vec_unpin(c);
    return rc;
}
int aura_vec_topk_query_f64(const double* query, size_t qdim, int64_t corpus_handle, size_t k,
                            int metric, AuraTopKItem* out_items, size_t* out_count) {
    if (!query || !out_items || !out_count)
        return -1;
    VecBuf* c = vec_retain_handle(corpus_handle);
    if (!c || qdim != c->dim) {
        vec_unpin(c);
        return -1;
    }
    int rc = -1;
    if (c->dtype == AURA_VEC_F32) {
        float stack_q[1024];
        float* qf = (qdim <= 1024u) ? stack_q : (float*)malloc(qdim * sizeof(float));
        if (qf && qdim > 0u) {
            double n2 = 0.0;
            for (size_t j = 0u; j < qdim; ++j) {
                qf[j] = (float)query[j];
                n2 += (double)qf[j] * (double)qf[j];
            }
            rc = vec_topk_f32_impl(qf, n2 > 0.0 ? (1.0 / sqrt(n2)) : 0.0, c, k, metric, out_items,
                                   out_count);
            if (qf != stack_q)
                free(qf);
        }
    } else {
        double n2 = dot_f64_scalar(query, query, qdim);
        rc = vec_topk_f64_impl(query, n2 > 0.0 ? (1.0 / sqrt(n2)) : 0.0, c, k, metric, out_items,
                               out_count);
    }
    vec_unpin(c);
    return rc;
}
double aura_vec_pair_metric_f64(const double* a, const double* b, size_t dim, int metric) {
    if (!a || !b || dim == 0u)
        return 0.0;
    if (metric == AURA_METRIC_DOT) {
#if AURA_HOT_HAVE_X86_SIMD
        return has_avx2_fma() ? dot_f64_avx2(a, b, dim) : dot_f64_scalar(a, b, dim);
#else
        return dot_f64_scalar(a, b, dim);
#endif
    }
    if (metric == AURA_METRIC_L2 || metric == AURA_METRIC_L2_SQ) {
#if AURA_HOT_HAVE_X86_SIMD
        double d2 = has_avx2_fma() ? l2sq_f64_avx2(a, b, dim) : l2sq_f64_scalar(a, b, dim);
#else
        double d2 = l2sq_f64_scalar(a, b, dim);
#endif
        if (d2 < 0.0)
            d2 = 0.0;
        return metric == AURA_METRIC_L2 ? sqrt(d2) : d2;
    }
    /* Cosine */
#if AURA_HOT_HAVE_X86_SIMD
    return has_avx2_fma() ? cosine_f64_avx2(a, b, dim) : cosine_f64_scalar(a, b, dim);
#elif AURA_HOT_HAVE_ARM64_NEON
    return cosine_f64_neon(a, b, dim);
#else
    return cosine_f64_scalar(a, b, dim);
#endif
}
int aura_vec_pair_metric_handles(int64_t ha, int64_t hb, int metric, double* out_val) {
    if (!out_val)
        return -1;
    VecBuf* a = vec_retain_handle(ha);
    VecBuf* b = vec_retain_handle(hb);
    if (!a || !b || a->rows != 1u || b->rows != 1u || a->dim != b->dim) {
        vec_unpin(a);
        vec_unpin(b);
        return -1;
    }
    AuraTopKItem item;
    size_t cnt = 0u;
    int rc = aura_vec_topk_handles(ha, hb, 1u, metric, &item, &cnt);
    if (rc == 0 && cnt == 1u)
        *out_val = item.score;
    vec_unpin(a);
    vec_unpin(b);
    return rc;
}
