/* Internal loader surface shared by the interpreter and the AOT image.
 * Not part of the extension ABI. */
#ifndef AURA_EXT_LOADER_H
#define AURA_EXT_LOADER_H

#include <stddef.h>
#include <stdint.h>

#include "../../include/aura_ext.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { AURA_EXT_NAME_CAP = 160, AURA_EXT_BLOB_BYTES = 1, AURA_EXT_BLOB_F64 = 2, AURA_EXT_BLOB_F32 = 3 };

typedef struct aura_ext_sym {
    char name[AURA_EXT_NAME_CAP];
    char sig[AURA_EXT_NAME_CAP];
    uint32_t effects;
    uint32_t flags;
    uint32_t nargs;
    void* fn;
    int image;
    int from_cfunc;
} aura_ext_sym;

/* 0 on failure. err receives a stable "error: ..." line. */
int aura_ext_load(const char* path, const char* owner, char* err, size_t err_cap);
int aura_ext_lookup(int image, const char* name, aura_ext_sym* out);
int aura_ext_is_registered(const char* qualified);
/* Second c-func of the same symbol is ignored. Does not fail the caller. */
void aura_ext_note_cfunc(const char* name, const char* sig, void* fn);
void aura_ext_set_host(const aura_host_api* host);
const aura_host_api* aura_ext_host(void);

int aura_ext_wait_fd_stub(int fd, uint32_t events, int64_t timeout_ms);
int aura_ext_offload_inline(void (*fn)(void* arg), void* arg);

uint32_t aura_ext_count_args(const char* sig);

/* Host-owned buffers addressed by a fixnum. Not a first-class bytes type. */
aura_v aura_ext_blob_make(const void* data, size_t elem_size, size_t count, int kind);
int aura_ext_blob_view(aura_v value, int kind, void** data, size_t* count);

/* mode 0: evaluator string heap. mode 1: JIT string pool.
 * Returns 0 and writes *out. Nonzero writes err. */
int aura_ext_invoke(void* fn, const int64_t* args, size_t nargs, int mode, int64_t* out, char* err,
                    size_t err_cap);

#ifdef __cplusplus
}
#endif

#endif
