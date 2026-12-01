#include "aura_rt.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int g_failed;

static void expect(int ok, const char* label) {
    if (!ok) {
        fprintf(stderr, "FAIL %s\n", label);
        g_failed++;
    }
}

static uint64_t bit_hash(int64_t key, void* ctx) {
    uint64_t hash = (uint64_t)key + 0x9e3779b97f4a7c15ull;
    (void)ctx;
    hash = (hash ^ (hash >> 30)) * 0xbf58476d1ce4e5b9ull;
    hash = (hash ^ (hash >> 27)) * 0x94d049bb133111ebull;
    return hash ^ (hash >> 31);
}

static int bit_same(int64_t left, int64_t right, void* ctx) {
    (void)ctx;
    return left == right;
}

static uint64_t text_hash(int64_t key, void* ctx) {
    const char* text = ((const char**)ctx)[key];
    uint64_t hash = 14695981039346656037ull;
    const unsigned char* cursor;
    for (cursor = (const unsigned char*)text; *cursor != 0; ++cursor) {
        hash ^= *cursor;
        hash *= 1099511628211ull;
    }
    return hash;
}

static int text_same(int64_t left, int64_t right, void* ctx) {
    const char** table = ctx;
    return strcmp(table[left], table[right]) == 0;
}

static void expect_float(double value, const char* want) {
    char buf[64];
    aura_rt_format_float(buf, sizeof buf, value);
    if (strcmp(buf, want) != 0) {
        fprintf(stderr, "FAIL float [%s] != [%s]\n", buf, want);
        g_failed++;
    }
}

typedef struct Grabbed {
    int n;
    int64_t slot[2];
} Grabbed;

static void grab_two(int64_t* slot, void* ctx) {
    Grabbed* grabbed = (Grabbed*)ctx;
    if (slot != 0 && grabbed->n < 2)
        grabbed->slot[grabbed->n++] = *slot;
}

static void gc_tests(void) {
    enum { kChain = 1000, kChurn = 5000 };
    int64_t held[4];
    int64_t slots[2];
    AuraRtFrame frame;
    int64_t head;
    int64_t car;
    int64_t cdr;
    int64_t discarded;
    uint32_t i;
    uint32_t id;
    Grabbed grabbed;
    for (i = 0; i < 4u; ++i)
        held[i] = AURA_V_VOID;
    aura_rt_reset();
    aura_rt_gc_set_stress(1);
    aura_rt_gc_set_limit(1u << 20);
    slots[0] = AURA_V_VOID;
    slots[1] = AURA_V_VOID;
    aura_rt_frame_push(&frame, slots, 2);
    for (i = 0; i < (uint32_t)kChain; ++i)
        expect(aura_rt_cons(aura_rt_box_fixnum((int64_t)i), slots[0], &slots[0]) == 0, "retain cons");
    /* The first cons finds an empty heap, so it grows instead of collecting. */
    expect(aura_rt_gc_collections() >= (uint32_t)kChain - 1u, "stress collected");
    expect(aura_rt_pair_count() == (uint32_t)kChain, "live chain kept");
    head = slots[0];
    for (i = 0; i < (uint32_t)kChain; ++i) {
        expect(aura_rt_car(head, &car) == 0, "car");
        expect(car == aura_rt_box_fixnum((int64_t)kChain - 1 - (int64_t)i), "car value");
        expect(aura_rt_cdr(head, &cdr) == 0, "cdr");
        head = cdr;
    }
    expect(head == AURA_V_VOID, "chain end");
    aura_rt_frame_pop(&frame);

    aura_rt_reset();
    aura_rt_gc_set_stress(0);
    aura_rt_gc_set_limit(1u << 20);
    slots[0] = AURA_V_VOID;
    aura_rt_frame_push(&frame, slots, 1);
    for (i = 0; i < (uint32_t)kChurn; ++i)
        expect(aura_rt_cons(aura_rt_box_fixnum(1), aura_rt_box_fixnum(2), &discarded) == 0,
               "ephemeral cons");
    aura_rt_gc_collect();
    expect(aura_rt_pair_count() == 0, "ephemeral reclaimed");
    aura_rt_frame_pop(&frame);

    aura_rt_reset();
    aura_rt_gc_set_stress(0);
    aura_rt_gc_set_limit(4);
    aura_rt_frame_push(&frame, held, 4);
    for (i = 0; i < 4u; ++i)
        expect(aura_rt_cons(aura_rt_box_fixnum((int64_t)i), AURA_V_VOID, &held[i]) == 0, "fill heap");
    expect(aura_rt_cons(aura_rt_box_fixnum(9), AURA_V_VOID, &discarded) != 0, "oom");
    expect(aura_rt_pair_count() == 4u, "oom keeps the live four");
    aura_rt_frame_pop(&frame);

    aura_rt_reset();
    aura_rt_gc_set_stress(1);
    aura_rt_gc_set_limit(1u << 20);
    slots[0] = AURA_V_VOID;
    aura_rt_frame_push(&frame, slots, 1);
    expect(aura_rt_cons(aura_rt_box_fixnum(3), aura_rt_box_fixnum(4), &slots[0]) == 0, "hash key");
    id = aura_rt_hash_new(bit_hash, bit_same, 0);
    expect(id != UINT32_MAX, "hash for pair key");
    expect(aura_rt_hash_set(id, slots[0], aura_rt_box_fixnum(5)) == 0, "hash set pair");
    slots[0] = AURA_V_VOID;
    for (i = 0; i < 50u; ++i)
        expect(aura_rt_cons(aura_rt_box_fixnum(1), aura_rt_box_fixnum(1), &discarded) == 0,
               "churn past the key");
    aura_rt_gc_collect();
    expect(aura_rt_pair_count() == 1u, "hash roots the key");
    grabbed.n = 0;
    aura_rt_hash_each(grab_two, &grabbed);
    expect(grabbed.n == 2, "hash still has a pair");
    expect(aura_rt_hash_ref(id, grabbed.slot[0], &car) == 0 && car == aura_rt_box_fixnum(5),
           "lookup after compact");
    aura_rt_frame_pop(&frame);
    aura_rt_reset();
}

int main(void) {
    const char* hello = "h\xC3\xA9llo";
    const unsigned char bad[] = {0xff, 'A'};
    const char* words[] = {"a", "b", "a"};
    uint32_t id;
    int64_t got = 0;
    int i;
    char written[32];
    FILE* mem = tmpfile();
    expect(AURA_VALUE_ABI == 4, "abi 4");
    expect(AURA_V_FALSE == 3 && AURA_V_TRUE == 7 && AURA_V_VOID == 11, "immediates");
    expect(aura_rt_unbox_fixnum(aura_rt_box_fixnum(3)) == 3, "box 3");
    expect(aura_rt_box_fixnum(AURA_FIXNUM_MAX) == (AURA_FIXNUM_MAX << 1), "box max");
    expect(aura_rt_utf8_count(hello, strlen(hello)) == 5, "héllo length");
    expect(aura_rt_utf8_at(hello, strlen(hello), 1) == 0xE9, "héllo ref");
    expect(aura_rt_utf8_count((const char*)bad, 2) == 2, "ill-formed byte is one unit");
    expect(aura_rt_utf8_at((const char*)bad, 2, 0) == 0xff, "ill-formed lead");
    expect(aura_rt_utf8_at(hello, strlen(hello), 9) < 0, "ref past end");
    expect_float(0.0, "0.0");
    expect_float(-0.0, "-0.0");
    expect_float(2.0, "2.0");
    expect_float(2.25, "2.25");
    expect_float(0.1, "0.1");
    expect_float(0.0001, "1e-04");
    expect_float(1e20, "1e+20");
    expect_float(1e-7, "1e-07");
    expect_float(1.0 / 0.0, "inf");
    expect_float(-1.0 / 0.0, "-inf");
    expect_float(0.0 / 0.0, "nan");
    id = aura_rt_hash_new(bit_hash, bit_same, 0);
    expect(id != UINT32_MAX, "hash new");
    for (i = 0; i < 40; ++i)
        expect(aura_rt_hash_set(id, i, i + 10) == 0, "hash set");
    expect(aura_rt_hash_freed_blocks() > 0, "grow freed the old block");
    expect(aura_rt_hash_ref(id, 0, &got) == 0 && got == 10, "ref 0");
    expect(aura_rt_hash_ref(id, 39, &got) == 0 && got == 49, "ref 39");
    expect(aura_rt_hash_set(id, 3, 99) == 0, "overwrite");
    expect(aura_rt_hash_ref(id, 3, &got) == 0 && got == 99, "ref overwrite");
    expect(aura_rt_hash_del(id, 3) == 0, "del");
    expect(aura_rt_hash_ref(id, 3, &got) != 0, "ref deleted");
    expect(aura_rt_hash_del(id, 3) == 0, "del absent");
    expect(aura_rt_hash_set(id, 3, 7) == 0, "reinsert");
    expect(aura_rt_hash_ref(id, 3, &got) == 0 && got == 7, "ref reinsert");
    id = aura_rt_hash_new(text_hash, text_same, (void*)words);
    expect(aura_rt_hash_set(id, 0, 1) == 0, "text set");
    expect(aura_rt_hash_set(id, 2, 9) == 0, "text same content");
    expect(aura_rt_hash_ref(id, 0, &got) == 0 && got == 9, "text collapsed");
    aura_rt_gc_safepoint();
    aura_rt_note_tail();
    aura_rt_error_boundary();
    gc_tests();
    expect(mem != 0, "tmpfile");
    if (mem != 0) {
        aura_rt_write_string("a\"b\\c", mem);
        rewind(mem);
        expect(fgets(written, sizeof written, mem) != 0, "write read");
        expect(strcmp(written, "\"a\\\"b\\\\c\"") == 0, "write escapes");
        fclose(mem);
    }
    aura_rt_reset();
    if (g_failed != 0) {
        fprintf(stderr, "%d failed\n", g_failed);
        return 1;
    }
    puts("ok");
    return 0;
}
