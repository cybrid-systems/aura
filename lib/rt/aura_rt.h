/* libaura_rt — C17 runtime for the --emit-c image (#5553, #5554).
 * Value tags come from aura_value_abi.h. This library does not define
 * JIT or epoch symbols. Pair cells are mark-compact exact-root GC.
 * Tail calls (#5555) and error propagation (#5556) have empty entry
 * points. Closure, cell, and vector storage stay in the image and are
 * reported through aura_rt_set_roots. */
#ifndef AURA_RT_H
#define AURA_RT_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "../aura_value_abi.h"

void aura_rt_gc_safepoint(void);
void aura_rt_note_tail(void);
void aura_rt_error_boundary(void);

/* One function activation. slots[0..n) are the only C locals the
 * collector rewrites. The image pops the same pointer it pushed. */
typedef struct AuraRtFrame {
    struct AuraRtFrame* prev;
    uint32_t n;
    int64_t* slots;
} AuraRtFrame;

void aura_rt_frame_push(AuraRtFrame* frame, int64_t* slots, uint32_t n);
void aura_rt_frame_pop(AuraRtFrame* frame);

typedef void (*aura_rt_slot_fn)(int64_t* slot, void* ctx);
typedef void (*aura_rt_root_fn)(aura_rt_slot_fn visit, void* ctx, void* root_ctx);
void aura_rt_set_roots(aura_rt_root_fn fn, void* root_ctx);

/* 0 writes a pair ref. -1 when the live set cannot grow under the limit. */
int aura_rt_cons(int64_t car, int64_t cdr, int64_t* out);
int aura_rt_car(int64_t pair, int64_t* out);
int aura_rt_cdr(int64_t pair, int64_t* out);
uint32_t aura_rt_pair_count(void);
void aura_rt_gc_collect(void);
uint32_t aura_rt_gc_collections(void);
void aura_rt_gc_set_stress(int on);
void aura_rt_gc_set_limit(uint32_t pairs);

/* Shortest round-trip spelling, then ".0" on a finite value with no
 * decimal point and no exponent. Matches format_float_shortest. */
size_t aura_rt_format_float(char* out, size_t cap, double value);

/* Scheme write of a string: quotes, and escapes for ", \, and controls. */
void aura_rt_write_string(const char* bytes, FILE* out);

/* Code points. An ill-formed byte is one unit. */
size_t aura_rt_utf8_count(const char* bytes, size_t len);
int aura_rt_utf8_at(const char* bytes, size_t len, size_t index);

/* Open-addressed table. Growth frees the previous block. hash_new
 * returns UINT32_MAX when the table list cannot grow. set/ref/del
 * return 0 on success (ref also writes *out); -1 when id is unknown
 * or the allocation failed. del returns 0 when the key was absent. */
uint32_t aura_rt_hash_new(uint64_t (*hash_fn)(int64_t key, void* ctx),
                          int (*same_fn)(int64_t left, int64_t right, void* ctx), void* ctx);
int aura_rt_hash_set(uint32_t id, int64_t key, int64_t val);
int aura_rt_hash_ref(uint32_t id, int64_t key, int64_t* out);
int aura_rt_hash_del(uint32_t id, int64_t key);
uint32_t aura_rt_hash_freed_blocks(void);
void aura_rt_hash_each(void (*fn)(int64_t* slot, void* ctx), void* ctx);
void aura_rt_hash_rehash_all(void);
void aura_rt_hash_reset(void);
/* Drop tables and the pair heap. The image does not call this; the
 * unit test does, so ASan sees no process-lifetime blocks. */
void aura_rt_reset(void);

int64_t aura_rt_box_fixnum(int64_t number);
int64_t aura_rt_unbox_fixnum(int64_t value);

#endif
