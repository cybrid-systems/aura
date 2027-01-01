/* libaura_rt — C17 runtime for the --emit-c image (#5553, #5554).
 * Value tags come from aura_value_abi.h. This library does not define
 * JIT or epoch symbols. Pair cells are mark-compact exact-root GC.
 * Closures, cells, vectors, the float pool, and the string/symbol
 * literal table live here. The image still reports error, linear, and
 * top-level slots through aura_rt_set_roots. Tail calls are lowered in
 * the image (#5555); aura_rt_note_tail stays empty. Error values
 * propagate in the image (#5556); aura_rt_error_boundary stays empty.
 * Pure primitives B1–B5 live in prim.c (#5557). The image supplies
 * strings, errors, and one-shot closure calls. */
#ifndef AURA_RT_H
#define AURA_RT_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "../aura_value_abi.h"

_Static_assert(AURA_VALUE_ABI == 4, "libaura_rt is written for value ABI 4");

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
/* Issue #6140: optional host GC write barrier for AOT-C reference writes
 * (old value before overwrite, new value). Standalone images leave it
 * null (their own collector is STW mark-compact at safepoints); a host
 * embedding an AOT-C image next to an incremental/generational cycle
 * installs the barrier so old->young edges are recorded. */
typedef void (*aura_rt_write_barrier_fn)(int64_t old_val, int64_t new_val, void* ctx);
void aura_rt_set_write_barrier(aura_rt_write_barrier_fn fn, void* ctx);
extern aura_rt_write_barrier_fn aura_rt_write_barrier_hook;

/* 0 writes a pair ref. -1 when the live set cannot grow under the limit. */
int aura_rt_cons(int64_t car, int64_t cdr, int64_t* out);
int aura_rt_car(int64_t pair, int64_t* out);
int aura_rt_cdr(int64_t pair, int64_t* out);
uint32_t aura_rt_pair_count(void);
void aura_rt_gc_collect(void);
uint32_t aura_rt_gc_collections(void);
void aura_rt_gc_set_stress(int on);
void aura_rt_gc_set_limit(uint32_t pairs);
/* #5841: while deferred (nested), cons grows the heap instead of
 * collecting, so pair refs held in C (an aura_ext call) do not move. */
void aura_rt_gc_defer(int on);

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
/* Drop tables, the pair heap, and the object counts. The image does
 * not call this; the unit test does, so ASan sees no process-lifetime
 * blocks. */
void aura_rt_reset(void);

int64_t aura_rt_box_fixnum(int64_t number);
int64_t aura_rt_unbox_fixnum(int64_t value);

/* Program literals. The same table is the string pool and the symbol
 * intern table. A symbol payload is an index into it. */
void aura_rt_set_literals(const char* const* lits, uint32_t n);
const char* aura_rt_lit_at(uint64_t idx);
int64_t aura_rt_string_ref(uint32_t idx);
int64_t aura_rt_symbol_ref(uint32_t idx);

/* Float pool. Identical bit patterns share one slot. Full pool returns void. */
int64_t aura_rt_box_f64_bits(uint64_t bits);
int64_t aura_rt_box_f64(double val);
double aura_rt_float_of(int64_t val);

/* 0 writes a ref. -1 when the fixed cap is full or the argument is not
 * the right shape. Capture and cell_set ignore a bad receiver. */
int aura_rt_closure_new(uint32_t func, uint32_t env_n, int64_t* out);
void aura_rt_closure_capture(int64_t clos, uint32_t env_idx, int64_t val);
int aura_rt_closure_open(int64_t clos, uint32_t* func, int64_t** env, uint32_t* env_n);
int aura_rt_cell_new(int64_t* out);
void aura_rt_cell_set(int64_t cell, int64_t val);
int aura_rt_cell_get(int64_t cell, int64_t* out);
int aura_rt_vec_new(const int64_t* items, uint32_t n, int64_t* out);
int aura_rt_vec_ref(int64_t vec, int64_t idx, int64_t* out);
int aura_rt_vec_set(int64_t vec, int64_t idx, int64_t val);
int aura_rt_vec_len(int64_t vec, uint32_t* out);

typedef struct AuraRtVec {
    int64_t* item;
    uint32_t len;
    uint8_t layout;
} AuraRtVec;
extern AuraRtVec* aura_rt_vecs;
extern uint32_t aura_rt_vec_count;

/* Mark or rewrite pair slots owned by this library. */
void aura_rt_visit_owned(aura_rt_slot_fn visit, void* ctx);
void aura_rt_objects_reset(void);

/* Mutable pair fields. -1 when the value is not a live pair. */
int aura_rt_set_car(int64_t pair, int64_t car);
int aura_rt_set_cdr(int64_t pair, int64_t cdr);

/* One table. len writes the live count. each_id visits live pairs. */
int aura_rt_hash_len(uint32_t id, uint32_t* out);
void aura_rt_hash_each_id(uint32_t id, void (*fn)(int64_t key, int64_t val, void* ctx), void* ctx);
/* New table with the same callbacks and live entries. UINT32_MAX on failure. */
uint32_t aura_rt_hash_clone(uint32_t id);

/* Pure primitives (#5557). The image installs the host before main. */
typedef struct AuraRtPrimHost {
    const char* (*bytes)(int64_t val, size_t* len);
    int64_t (*string)(const char* text, size_t len);
    int64_t (*string_mut)(const char* text, size_t len);
    int (*store)(int64_t val, const char* text, size_t len);
    int64_t (*type_error)(const char* msg);
    int64_t (*bare_error)(void);
    int (*is_error)(int64_t val);
    int (*is_proc)(int64_t val);
    int64_t (*call)(int64_t callee, int64_t* args, uint32_t argc);
} AuraRtPrimHost;

void aura_rt_prim_set_host(const AuraRtPrimHost* host);
int aura_rt_prim_known(const char* name);
int64_t aura_rt_prim_apply(const char* name, int64_t* args, uint32_t argc);
void aura_rt_prim_trace(void (*fn)(int64_t* slot, void* ctx), void* ctx);
void aura_rt_prim_reset(void);

/* Native C FFI runtime (#5719): dlopen/dlsym, signature dispatch, opaques, views, handles. */
enum { AURA_RT_TY_OPAQUE = 6u, AURA_RT_TY_FFI_FN = 7u, AURA_RT_TY_VIEW = 9u };

void aura_rt_ffi_set_host(const AuraRtPrimHost* host);
void aura_rt_ffi_reset(void);
int aura_rt_ffi_is_known_prim(const char* name);
int64_t aura_rt_ffi_apply_prim(const char* name, int64_t* args, uint32_t argc);
int64_t aura_rt_ffi_call(int64_t callee, int64_t* args, uint32_t argc);
int aura_rt_ffi_is_fn(int64_t val);
int aura_rt_ffi_is_opaque(int64_t val);
int aura_rt_ffi_is_view(int64_t val);
/* #5711: -1 unless both are bytes values, else 0 / 1 by content. */
int aura_rt_bytes_equal(int64_t a, int64_t b);

/* Native hot-path primitives (#5723): Aho-Corasick & f32/f64 batch vector top-k. */
void aura_rt_hot_set_host(const AuraRtPrimHost* host);
int aura_rt_hot_is_known_prim(const char* name);
int64_t aura_rt_hot_apply_prim(const char* name, int64_t* args, uint32_t argc);

#endif
