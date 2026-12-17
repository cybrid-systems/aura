/* include/aura_ext.h — stable C ABI for native Aura extensions (AURA_EXT_ABI 1).
 *
 * C99, includable from C++. Value words are aura_v, the ABI 4 encoding in
 * lib/aura_value_abi.h (including the #6049 additive inline float immediate
 * kinds; use AURA_IS_FLOAT / AURA_IS_POOLED_FLOAT, never a raw payload test).
 * Do not invent a second representation.
 *
 * An extension exports:
 *   const uint32_t aura_ext_abi;        AURA_EXT_ABI
 *   const uint32_t aura_ext_value_abi;  AURA_VALUE_ABI (4)
 *   int aura_ext_init(const aura_host_api* host,
 *                     void (*reg)(const aura_prim_desc*));
 *
 * reg is valid only during aura_ext_init. The host pointer stays valid for
 * later calls. Extensions return error values; they do not throw C++
 * exceptions across this boundary and they do not abort.
 *
 * Compile a .so with -I <repo>/include (the header includes the value ABI
 * by a path relative to itself).
 */
#ifndef AURA_EXT_H
#define AURA_EXT_H

#include <stddef.h>
#include <stdint.h>

#include "../lib/aura_value_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AURA_EXT_ABI 1
/* Feature macro: this header declares aura_host_api.make_rows (#5856), so
 * an extension can compile one source against older and newer headers. */
#define AURA_EXT_HAS_MAKE_ROWS 1
/* Feature macro: aura_host_api.make_rows_typed and aura_cell (#5856). */
#define AURA_EXT_HAS_MAKE_ROWS_TYPED 1

typedef int64_t aura_v;

#define AURA_EXT_EFFECT_NETWORK (1u << 0)
#define AURA_EXT_EFFECT_IO_READ (1u << 1)
#define AURA_EXT_EFFECT_IO_WRITE (1u << 2)
#define AURA_EXT_EFFECT_EXEC (1u << 3)

#define AURA_EXT_PURE (1u << 0)
#define AURA_EXT_BLOCKING (1u << 1)
#define AURA_EXT_FIBER_AWARE (1u << 2)
#define AURA_EXT_NO_ALLOC (1u << 3)
/* #5736: the primitive stores a heap reference through a host store helper.
 * The host API exposes no store helper today (make_* only mints values), so
 * nothing sets this flag yet; declaring it now keeps the barrier ABI stable
 * for the day a store helper is added. An extension that writes a reference
 * without this flag is a missed write barrier: the loader copies the flag
 * into aura_ext_sym.flags, and check_gc_write_barrier_coverage.py fails the
 * build when a store-shaped host helper appears without the flag plumbing. */
#define AURA_EXT_WRITES_REF (1u << 4)

#define AURA_EXT_OK 0
#define AURA_EXT_ENOTSUP 1   /* no fd wait in this process (AOT image) */
#define AURA_EXT_ETIMEDOUT 2 /* wait_fd: the timeout passed first */
#define AURA_EXT_ECANCELED 3 /* wait_fd: fiber:cancel woke the waiter */
#define AURA_EXT_EINVAL 4    /* bad fd, events, or callback */
#define AURA_EXT_EIO 5       /* poll or epoll failed */

/* wait_fd events. */
#define AURA_EXT_FD_READ (1u << 0)
#define AURA_EXT_FD_WRITE (1u << 1)

/* Threads (#5702).
 *
 * BLOCKING: the host runs the primitive on its offload pool when the caller
 * is a scheduler fiber; the fiber parks and its worker keeps running other
 * fibers. Outside a scheduler (a plain script, a CLI thread fiber, an AOT
 * image) the call runs on the caller's thread. On the pool thread the host
 * serves the arguments from a copy taken before the call, and every value
 * the primitive makes (make_string, make_float, make_error, make_handle) is
 * a pending value that becomes real when the call returns to the fiber. A
 * pending value is valid only as the primitive's return value or as an
 * argument to another host call during the same call; do not keep it.
 * make_bytes, make_external_bytes, make_f64_vector and make_f32_vector
 * are pending values too (#5842), and so are make_vector and make_list
 * (#5841). make_int works as usual.
 * fiber:cancel during a BLOCKING call returns the 'cancelled symbol to the
 * caller at once; the C call is not interrupted, its result is dropped when
 * it ends, and the finalizer of every handle it made is run.
 *
 * FIBER_AWARE: the primitive calls wait_fd itself. wait_fd parks a scheduler
 * fiber on the scheduler's epoll (a CLI thread fiber polls in 20 ms slices,
 * plain code blocks in poll) and returns AURA_EXT_OK when the fd is ready,
 * AURA_EXT_ETIMEDOUT, or AURA_EXT_ECANCELED. timeout_ms < 0 waits forever.
 * A cancel stays pending on the fiber after ECANCELED.
 *
 * offload(fn, arg) runs fn(arg) on the pool and parks the calling fiber until
 * fn returns; it never returns earlier, so arg may live on the caller's stack.
 * fn must not call host functions (they return void or -1 there). Outside a
 * scheduler fiber it calls fn(arg) directly. Returns AURA_EXT_OK or
 * AURA_EXT_EINVAL. */

typedef struct aura_bytes_view {
    const uint8_t* data;
    size_t len;
    void (*release)(void* cookie);
    void* cookie;
} aura_bytes_view;

typedef struct aura_f64_view {
    const double* data;
    size_t len;
    void (*release)(void* cookie);
    void* cookie;
} aura_f64_view;

typedef struct aura_f32_view {
    const float* data;
    size_t len;
    void (*release)(void* cookie);
    void* cookie;
} aura_f32_view;

/* size is sizeof(aura_host_api) as compiled by the host. Later fields are
 * additive. Callers must not read past size. */
/* #5856: one cell of make_rows_typed. */
enum {
    AURA_CELL_VALUE = 0,  /* u.v, any aura_v */
    AURA_CELL_INT = 1,    /* u.i (a float when outside the fixnum range) */
    AURA_CELL_FLOAT = 2,  /* u.f */
    AURA_CELL_STRING = 3, /* u.p, len bytes of UTF-8 */
    AURA_CELL_BYTES = 4,  /* u.p, len bytes */
    AURA_CELL_FLOATS = 5  /* u.p, len doubles -> a vector of floats */
};
typedef struct aura_cell {
    uint32_t kind;
    uint32_t len;
    union {
        aura_v v;
        int64_t i;
        double f;
        const void* p;
    } u;
} aura_cell;

typedef struct aura_host_api {
    uint32_t size;
    uint32_t abi;
    uint32_t value_abi;

    aura_v (*make_int)(int64_t number);
    int (*as_int)(aura_v value, int64_t* out);

    aura_v (*make_float)(double number);
    int (*as_float)(aura_v value, double* out);

    aura_v (*make_string)(const char* bytes, size_t len);
    /* Pointer is valid until the next host call on this thread. */
    int (*string_data)(aura_v value, const char** data, size_t* len);

    /* #5842: make_bytes copies into a first-class Aura bytes value
     * (bytes? is #t). bytes_view accepts bytes and strings only; the view
     * is valid while the value is alive. */
    aura_v (*make_bytes)(const uint8_t* bytes, size_t len);
    int (*bytes_view)(aura_v value, aura_bytes_view* out);

    /* #5842: f64 / f32 vectors are first-class bytes holding the elements
     * in native order (read with bytes-ref 'f64le / 'f32le on little-endian
     * hosts). f64_view and
     * f32_view accept bytes or a string whose length is a whole number of
     * elements and whose data is aligned for the element type; -1 otherwise. */
    aura_v (*make_f64_vector)(const double* data, size_t len);
    int (*f64_view)(aura_v value, aura_f64_view* out);

    aura_v (*make_f32_vector)(const float* data, size_t len);
    int (*f32_view)(aura_v value, aura_f32_view* out);

    aura_v (*make_error)(const char* message);

    /* Finalizer is a C function called once from c-close!, or NULL.
     * Same slot shape as a c-handle. */
    aura_v (*make_handle)(void* ptr, void (*finalizer)(void* ptr));
    int (*handle_ptr)(aura_v value, void** out);

    /* #5702: see "Threads" above. */
    int (*wait_fd)(int fd, uint32_t events, int64_t timeout_ms);
    int (*offload)(void (*fn)(void* arg), void* arg);

    /* #5842: zero-copy bytes. Aura reads data in place; the host calls
     * release(cookie) exactly once, when the value is no longer reachable,
     * or at once if the call fails. data must stay valid and unchanged
     * until then. Check size before using this field. */
    aura_v (*make_external_bytes)(const uint8_t* data, size_t len, void (*release)(void* cookie),
                                  void* cookie);

    /* #5841: a vector or a proper list of len values, copied from items
     * (any aura_v: fixnums, floats, strings, bytes, handles, vectors,
     * lists). Every value made with make_* stays alive until the
     * extension call returns, so a row can be built in a stack array and
     * handed over in one call. On a BLOCKING pool thread the result is a
     * placeholder like the other make_* values. Check size before use. */
    aura_v (*make_vector)(const aura_v* items, size_t len);
    aura_v (*make_list)(const aura_v* items, size_t len);

    /* #5856: a list of nrows rows, each a proper list of ncols values taken
     * from cells (row major, nrows * ncols entries), built in one host call
     * (one lock for every pair instead of one make_list per row). Same
     * lifetime and BLOCKING rules as make_list. Check size before use. */
    aura_v (*make_rows)(const aura_v* cells, size_t nrows, size_t ncols);

    /* #5856: make_rows over typed cells. The extension describes each value
     * in place (an int, a float, string / bytes data it still owns, a float
     * vector) and the host mints all of them in bulk: one lock for the
     * strings, one pool lock for the floats, one owner block for all the
     * bytes (each bytes value is a view into it), then the rows as one pair
     * run. Data pointers are read only during the call. Same result, lifetime
     * and BLOCKING rules as building the values with make_* and calling
     * make_rows. Check size before use. */
    aura_v (*make_rows_typed)(const aura_cell* cells, size_t nrows, size_t ncols);
} aura_host_api;

typedef struct aura_prim_desc {
    const char* name;
    const char* sig; /* same signature syntax as c-func */
    uint32_t effects;
    uint32_t flags;
    aura_v (*fn)(const aura_v* args, size_t nargs);
} aura_prim_desc;

int aura_ext_init(const aura_host_api* host, void (*reg)(const aura_prim_desc*));

#ifdef __cplusplus
}
#endif

#endif /* AURA_EXT_H */
