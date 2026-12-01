/* libaura_rt — C17 runtime for the --emit-c image (#5553).
 * Value tags come from aura_value_abi.h. This library does not define
 * JIT or epoch symbols. GC (#5554), tail calls (#5555) and error
 * propagation (#5556) have entry points below and no implementation. */
#ifndef AURA_RT_H
#define AURA_RT_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "../aura_value_abi.h"

void aura_rt_gc_safepoint(void);
void aura_rt_note_tail(void);
void aura_rt_error_boundary(void);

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
/* Drop every table. The image does not call this; the unit test does,
 * so ASan sees no process-lifetime blocks. */
void aura_rt_reset(void);

int64_t aura_rt_box_fixnum(int64_t number);
int64_t aura_rt_unbox_fixnum(int64_t value);

#endif
