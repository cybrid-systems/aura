/* aura_value_abi.h -- single source of truth for the Aura value encoding
 * (issue #4502 step 1). Plain C99/C++ so it can be included by
 * lib/runtime.c, src/compiler/value_tags.h, the AOT preamble (main.cpp
 * emits it verbatim via AURA_VALUE_ABI_TEXT) and downstream C kernels
 * (aura-kernel-sink sink_abi.h checks AURA_VALUE_ABI).
 *
 * Layout (ABI 4, #4482 + #4502 steps 4/5):
 *   bit0 == 0     Fixnum, payload v >> 1, symmetric [-2^62, 2^62-1]
 *   low2 == 01    Ref (pairs in runtime.c: index = v >> 2)
 *   low2 == 11    Immediate: v = (payload << 8) | (kind << 2) | 3
 *                 kind = (v >> 2) & 0x3F, payload = (uint64)v >> 8
 *                 kind 0/1/2 = #f/#t/void (payload 0 => raw 3/7/11);
 *                 void (11) is also the empty list '(). kind 3 = the
 *                 unspecified value (raw 15) of (if #f #f) / when / unless,
 *                 distinct from '() (#4502 step 4),
 *                 kind 8 = boxed Float, kind 9 = boxed String (payload =
 *                 pool index, up to 2^56). No range comparisons.
 *                 kind 10 = interned Symbol (payload = symbol-table index,
 *                 ABI-additive: kind 10 was unassigned, so every existing
 *                 encoding above keeps its exact bits — Issue #4727).
 * Change anything here => bump AURA_VALUE_ABI; static_asserts in
 * value_tags.h and runtime.c keep the copies honest. */
#ifndef AURA_VALUE_ABI_H
#define AURA_VALUE_ABI_H

#include <stdint.h>

#define AURA_VALUE_ABI 4

#define AURA_IMM_KIND_SHIFT 2
#define AURA_IMM_KIND_MASK 0x3FLL
#define AURA_IMM_PAYLOAD_SHIFT 8
#define AURA_IMM_LOW8(kind) ((((long long)(kind)) << AURA_IMM_KIND_SHIFT) | 3)
#define AURA_IMM(kind, payload)                                                                    \
    ((long long)((((unsigned long long)(payload)) << AURA_IMM_PAYLOAD_SHIFT) |                     \
                 (unsigned long long)AURA_IMM_LOW8(kind)))
#define AURA_IMM_KIND(v) ((((long long)(v)) >> AURA_IMM_KIND_SHIFT) & AURA_IMM_KIND_MASK)
#define AURA_IMM_PAYLOAD(v) (((unsigned long long)(v)) >> AURA_IMM_PAYLOAD_SHIFT)

#define AURA_KIND_FALSE 0
#define AURA_KIND_TRUE 1
#define AURA_KIND_VOID 2
#define AURA_KIND_UNSPEC 3
#define AURA_KIND_FLOAT 8
#define AURA_KIND_STRING 9
/* Issue #4727: interned symbol atom. Same immediate shape as String; the
 * payload indexes the evaluator-global symbol table, so two symbols with
 * the same name share one payload and eq? is bit identity. */
#define AURA_KIND_SYMBOL 10

#define AURA_V_FALSE 3LL
#define AURA_V_TRUE 7LL
#define AURA_V_VOID 11LL
#define AURA_V_UNSPEC 15LL
#define AURA_FLOAT_LOW8 35LL  /* AURA_IMM_LOW8(AURA_KIND_FLOAT) */
#define AURA_STRING_LOW8 39LL /* AURA_IMM_LOW8(AURA_KIND_STRING) */
#define AURA_SYMBOL_LOW8 43LL /* AURA_IMM_LOW8(AURA_KIND_SYMBOL) */

#define AURA_FIXNUM_MAX ((long long)((1ULL << 62) - 1))
#define AURA_FIXNUM_MIN (-AURA_FIXNUM_MAX - 1)

#define AURA_CLOSURE_ID_HIGH_BIT (1ULL << 48)

#define AURA_IS_FIXNUM(v) ((((long long)(v)) & 1) == 0)
#define AURA_IS_PAIR(v) ((((long long)(v)) & 3) == 1)
#define AURA_IS_SPECIAL(v)                                                                         \
    (((long long)(v)) == AURA_V_FALSE || ((long long)(v)) == AURA_V_TRUE ||                        \
     ((long long)(v)) == AURA_V_VOID || ((long long)(v)) == AURA_V_UNSPEC)
#ifdef __cplusplus
#define AURA_VABI_FN inline constexpr
#define AURA_VABI_NOEXCEPT noexcept
#else
#define AURA_VABI_FN static inline
#define AURA_VABI_NOEXCEPT
#endif

/* Issue #6049: additive immediate float encoding (ABI 4 stays compatible
 * for every previously valid word). Unused Immediate kinds now carry exact
 * IEEE-754 bits for two dense subsets, while other floats keep the ImmKind 8
 * pool index:
 *   low3(bits) == 0: kind = 32 + high5(bits >> 3), payload = low56(bits >> 3)
 *   low3(bits) == 1 and high5(bits >> 3) < 25:
 *       kind = high5 < 4 ? 4 + high5 : 7 + high5, payload = low56(bits >> 3)
 * Kinds 0..3 are specials, 8 is pooled Float, 9 String, 10 Symbol. The
 * immediate float predicate is therefore kind >= 4 && kind != 9 && kind != 10.
 * Pooled floats remain exactly the old 0xFF low byte (AURA_FLOAT_LOW8). */
AURA_VABI_FN int aura_abi_is_float(uint64_t word) AURA_VABI_NOEXCEPT {
    if ((word & 3ULL) != 3ULL)
        return 0;
    const unsigned kind = (word >> 2U) & 0x3FULL;
    return (kind >= 4U && kind != 9U && kind != 10U) ? 1 : 0;
}

AURA_VABI_FN int aura_abi_float_is_pooled(uint64_t word) AURA_VABI_NOEXCEPT {
    return ((word & 0xFFULL) == 35ULL) ? 1 : 0;
}

AURA_VABI_FN uint64_t aura_abi_try_inline_float(uint64_t bits) AURA_VABI_NOEXCEPT {
    const uint64_t low3 = bits & 7ULL;
    const uint64_t compressed = bits >> 3U;
    const uint64_t high5 = compressed >> 56U;
    const uint64_t payload = compressed & ((1ULL << 56U) - 1ULL);
    uint64_t kind = 0;
    if (low3 == 0U) {
        kind = 32ULL + high5;
    } else if (low3 == 1ULL && high5 < 25ULL) {
        kind = high5 < 4ULL ? (4ULL + high5) : (7ULL + high5);
    } else {
        return 0;
    }
    return (payload << 8U) | (kind << 2U) | 3ULL;
}

AURA_VABI_FN uint64_t aura_abi_inline_float_bits(uint64_t word) AURA_VABI_NOEXCEPT {
    const unsigned kind = (word >> 2U) & 0x3FULL;
    const uint64_t payload = word >> 8U;
    uint64_t high5 = 0;
    uint64_t low3 = 0;
    if (kind >= 32) {
        high5 = kind - 32;
        low3 = 0;
    } else if (kind >= 4 && kind <= 7) {
        high5 = kind - 4;
        low3 = 1;
    } else if (kind >= 11 && kind <= 31) {
        high5 = kind - 7;
        low3 = 1;
    }
    return (((high5 << 56U) | payload) << 3U) | low3;
}

#define AURA_IS_FLOAT(v) (aura_abi_is_float((uint64_t)(v)) != 0)
#define AURA_IS_POOLED_FLOAT(v) (aura_abi_float_is_pooled((uint64_t)(v)) != 0)
#define AURA_IS_STRING(v) ((((long long)(v)) & 0xFF) == AURA_STRING_LOW8)
#define AURA_IS_SYMBOL(v) ((((long long)(v)) & 0xFF) == AURA_SYMBOL_LOW8)
#define AURA_FLOAT_IDX(v) ((long long)AURA_IMM_PAYLOAD(v))
#define AURA_STRING_IDX(v) ((long long)AURA_IMM_PAYLOAD(v))
#define AURA_SYMBOL_IDX(v) ((long long)AURA_IMM_PAYLOAD(v))
#define AURA_MAKE_FLOAT(i) AURA_IMM(AURA_KIND_FLOAT, (i))
#define AURA_MAKE_STRING(i) AURA_IMM(AURA_KIND_STRING, (i))
#define AURA_MAKE_SYMBOL(i) AURA_IMM(AURA_KIND_SYMBOL, (i))

/* Issue #4714: string payload index spaces (in-band; AURA_VALUE_ABI stays 4).
 *
 * A String payload is 56 bits (kind 9 occupies the whole low byte, so there
 * is no spare tag bit for a second index space without changing what
 * AURA_IS_STRING means for every existing reader). The payload is therefore
 * read as
 *     payload = (space << AURA_STR_SPACE_SHIFT) | slot,  slot < 2^48
 * where space 0 is the one legacy shared string heap (Evaluator::
 * string_heap_). Every value minted before #4714 has payload < 2^48 because
 * a heap of 2^48 std::string slots is far past the addressable memory of any
 * machine this runs on, so space 0 keeps the exact bits it always had and
 * AURA_STRING_IDX(v) is still the shared index for every such value.
 *
 * Why not a kind/owner bit: AURA_IS_STRING / AURA_IS_FLOAT / AURA_IS_SYMBOL
 * compare the whole low byte, so a second String kind (say 11) would make
 * every existing is_string / string? / string-length / hash / tenant gate
 * site disagree with the encoder unless every one of them is edited in the
 * same commit - 1431 references to the heap object alone. A payload field is
 * invisible to every tag predicate: no reader changes behaviour on a space-0
 * value, and the AOT preamble (AURA_VALUE_ABI_TEXT) and the JIT emit the
 * identical immediates.
 *
 * A non-zero space must index a heap that outlives every value that can
 * reach it (space 0's heap lives as long as the Evaluator). A per-fiber
 * nursery that dies at fiber exit cannot be a space: any minted string is
 * stored into shared structures (pairs_, cells_, env frames) immediately, so
 * a payload can outlive its owner and the reclaim only traces space 0. */
#define AURA_STR_SPACE_SHIFT 48
#define AURA_STR_SPACE_MASK 0xFFULL
#define AURA_STR_SLOT_MASK ((1ULL << AURA_STR_SPACE_SHIFT) - 1)
#define AURA_STRING_SPACE(v) ((unsigned)(AURA_IMM_PAYLOAD(v) >> AURA_STR_SPACE_SHIFT))
#define AURA_STRING_SLOT(v) (AURA_IMM_PAYLOAD(v) & AURA_STR_SLOT_MASK)
#define AURA_MAKE_STRING_SPACED(space, slot)                                                       \
    AURA_IMM(AURA_KIND_STRING,                                                                     \
             ((((unsigned long long)(space)) << AURA_STR_SPACE_SHIFT) | (unsigned long long)(slot)))

#endif /* AURA_VALUE_ABI_H */
