# aura_ext ABI

Hand-written C, `c-func`, and an AOT-C image share one native primitive
table. The public header is `include/aura_ext.h` (`AURA_EXT_ABI` 1). Values
are the ABI 4 words in `lib/aura_value_abi.h`. This ABI does not add a third
encoding, and it does not bump `AURA_VALUE_ABI`.

A `.so` exports three symbols:

```c
const uint32_t aura_ext_abi;        /* AURA_EXT_ABI */
const uint32_t aura_ext_value_abi;  /* AURA_VALUE_ABI, currently 4 */
int aura_ext_init(const aura_host_api* host,
                  void (*reg)(const aura_prim_desc*));
```

`reg` is valid only during `aura_ext_init`. The host pointer stays valid for
later calls. An extension returns an error value. It does not throw a C++
exception across the boundary and it does not abort. The loader checks
`aura_ext_abi` and `aura_ext_value_abi` before calling `init`. A major
mismatch, a missing `aura_ext_init`, or a second registration of the same
qualified name fails the load, closes the library, and returns a queryable
error. The process keeps running.

## Calling the extension

`(require "std/ffi" all:)` installs `ext:load`, `ext:func`, and
`ext:registered?` behind the same ffi grant as `c-load` / `c-func`.

```
(ext:load path package)       ; image handle, or an error
(ext:func image "adler32")    ; ordinary procedure
(ext:registered? "demo:adler32")
```

`package` is the owner prefix. A descriptor named `adler32` is stored as
`demo:adler32`. A name that already contains `:` is kept as written. That
prefix is what a later capability check (#5700) will use. This ABI records
it and does not intersect capabilities.

`c-func` still uses the unboxed C call. It also notes a row `c:<symbol>` on
this table. Noting the same C symbol twice does not fail. The call itself
does not go through the tagged trampoline.

The tagged call passes `aura_v` words and returns an `aura_v`. Interpreter,
JIT, and `--emit-binary` each install their own `aura_host_api` and call
that same function pointer. JIT dispatch is the FFI closure path (#5717): a
fast tagged invoke when the descriptor is registered, otherwise
`aura_jit_call_ffi_closure`, which stays in native code.

An error value in an argument position does not enter the C function
(#5903). The call's result is that error, and arguments after it are not
evaluated, the same as a primitive. A zero-arity primitive given an extra
error returns that error rather than an arity mismatch. Every `ext:func`
propagates; none of them is an observer the way `error?` and `display` are.
`c-func` is unchanged.

Flags are stored on the row:

- `AURA_EXT_PURE` — a later compiler may constant-fold the call. Nothing
  folds it yet. Inside an integer named-let loop the interpreter calls a
  PURE primitive in place (see below).
- `AURA_EXT_BLOCKING` — called from a scheduler fiber, the call runs on the
  offload pool and the fiber parks (see Threads). Elsewhere it runs on the
  calling thread.
- `AURA_EXT_FIBER_AWARE` — the extension calls `wait_fd` itself and stays on
  the calling thread.
- `AURA_EXT_NO_ALLOC` — the extension promises not to allocate. The runtime
  does not skip a safepoint for that flag yet.

In the interpreter, a call `(f <int> ...)` in an integer named-let loop
(the loop accelerator of #5066) calls the function pointer directly when `f`
is a free variable bound to a PURE primitive that is neither BLOCKING nor
FIBER_AWARE, has at most four arguments, and is called with its registered
arity. The arguments are fixnum operands evaluated each step and passed as
tagged words, as `apply_closure` passes them. The answer must be a fixnum.
Anything else (an error value, a float, a string) makes the interpreter run
that step again through `apply_closure`, so the primitive is called a second
time for that step; PURE is what makes that safe. An argument that is not a
fixnum, including an error, misses before that call, and the retry propagates
the error without entering C (#5903). Any other call, including
a non-PURE primitive, goes through `apply_closure` once per call.

Effect bits (`NETWORK`, `IO_READ`, `IO_WRITE`, `EXEC`) are stored and not
enforced here.

## Host API

`aura_host_api.size` is `sizeof(aura_host_api)` on the host. New fields are
added at the end. The host provides:

- fixnum and float constructors and views, using the process's real float
  pool
- strings
- bytes: `make_bytes` copies into a first-class Aura bytes value (`bytes?`
  is `#t`, `bytes-ref`, `bytes-slice` and the rest of `std/bytes` work on
  it, and the GC frees it). `make_external_bytes(data, len, release,
  cookie)` wraps the extension's buffer without a copy: `data` must stay
  valid and unchanged until the host calls `release(cookie)`, which it
  does exactly once — when the value becomes unreachable (interpreter and
  `--jit`; in an AOT-C image, at `c-close!` of the value), or at once when
  the call fails. `bytes_view` accepts bytes and strings only; it returns
  -1 for anything else, including a fixnum. Check `size` before using
  `make_external_bytes`.
- f64 and f32 vectors: `make_f64_vector` / `make_f32_vector` copy into a
  first-class bytes value holding the elements in native order (`bytes?` is
  `#t`; read element `i` with `(bytes-ref b (* 8 i) 'f64le)` /
  `(bytes-ref b (* 4 i) 'f32le)` on little-endian hosts). `f64_view` /
  `f32_view` accept bytes or a string whose length is a whole number of
  elements and whose data is aligned for the element type, and return -1
  otherwise (an unaligned `bytes-slice`, a fixnum).
- `make_vector(items, len)` and `make_list(items, len)`: a vector or proper
  list of any values (numbers, strings, bytes, handles, vectors, lists) in
  one call. Every value made with `make_*` during a call stays alive until
  the call returns, so a row can be filled in a stack array and handed
  over at once; `examples/aura-ext/demo.c` `rows` returns a list of
  8-element mixed rows. On a BLOCKING pool thread the container is a
  placeholder like the other `make_*` values, and its placeholder items
  become real values with it on the calling thread. In an AOT-C image the
  pair heap does not collect during an extension call.
- `make_rows(cells, nrows, ncols)`: a list of `nrows` rows, each a proper
  list of `ncols` values from `cells` (row major), in one call. The
  interpreter mints every pair under one lock, so a batch decoder (a
  database driver returning rows) pays per value only for the values
  themselves. Same lifetime and BLOCKING rules as `make_list`;
  `examples/aura-ext/demo.c` `list_rows` builds 4-column rows with it.
- `make_rows_typed(cells, nrows, ncols)` (`AURA_EXT_HAS_MAKE_ROWS_TYPED`):
  the same rows from `aura_cell`s that describe each value in place
  instead of making it first: `AURA_CELL_INT` (`u.i`), `AURA_CELL_FLOAT`
  (`u.f`), `AURA_CELL_STRING` / `AURA_CELL_BYTES` (`u.p`, `len` bytes the
  extension still owns), `AURA_CELL_FLOATS` (`u.p`, `len` doubles, a
  vector of floats) and `AURA_CELL_VALUE` (`u.v`, any value). The host
  mints in bulk: the floats under one pool lock, the strings under one
  heap lock, all the bytes cells in one owner block (each value is a view
  into it, freed when the last view is gone), then the pairs as one run.
  Data pointers are read only during the call. The result equals making
  each value with `make_*` and calling `make_rows`; on a BLOCKING pool
  thread, under `--jit` and in an AOT-C image it is built exactly that
  way. `examples/aura-ext/demo.c` `typed_rows` builds 6-column rows with
  it.
- Strings from `make_string` are fresh, unique values (as before); the
  interpreter no longer enters them in its content index, the same rule as
  the cells of `csv->rows`.
- error values
- handles with a C finalizer, closed by `c-close!` the same way as a
  `c-handle`
- `wait_fd` and `offload`

String and byte view pointers are valid until the next host call on this
thread.

## Threads

`examples/aura-ext/demo.c` shows each case below (`sleep_ms`, `slow_echo`,
`slow_float`, `slow_handle`, `wait_read`, `offload_sum`).

**BLOCKING.** On a scheduler fiber (`aura serve`, `--serve-async-bench`) the
host copies the arguments, submits the call to the offload pool
(`AURA_OFFLOAD_THREADS`, default `min(cores, 8)`), and parks the fiber; the
worker keeps running other fibers. Eight fibers calling `sleep_ms(200)` on
one worker finish in about 200 ms. Outside a fiber, or when the pool is
full, the call runs inline. On the pool thread the host API works on the
copied arguments: views read them, and `make_*` return placeholders that
become real values on the calling thread when the call returns. Do not
keep an argument word or view pointer past the call.

**Cancel.** `fiber:cancel` wakes the parked fiber at once and the call
returns `'cancelled`. The pool thread finishes the C function; the host then
drops its result and runs the finalizer of any handle it made. The copied
arguments belong to the host until then, so the extension sees valid
arguments even after a cancel.

**wait_fd.** `wait_fd(fd, AURA_EXT_FD_READ | AURA_EXT_FD_WRITE, timeout_ms)`
parks the fiber on the scheduler poller and returns `AURA_EXT_OK`,
`AURA_EXT_ETIMEDOUT`, `AURA_EXT_ECANCELED`, or `AURA_EXT_EIO`
(`timeout_ms < 0` waits forever). Off a fiber, and in `--emit-binary`
images, it uses `poll`; inside a `BLOCKING` call or an `offload` job it
polls on the pool thread. Unknown event bits or a negative fd return
`AURA_EXT_EINVAL`.

**offload.** `offload(fn, arg)` runs `fn(arg)` on the pool and waits; the
fiber parks if there is one. It cannot be cancelled, so `arg` may live on
the caller's stack. `fn` must not call the host API (calls return 0 or -1).

## Errors

The loader writes one line to stderr and returns an error value:

- `error: abi N does not match 1`
- `error: value_abi N does not match 4`
- `error: abi symbol missing`
- `error: missing aura_ext_init`
- `error: duplicate primitive "demo:adler32"`
- `error: primitive "adler32" is not registered`

`(error? ...)` reads the value without failing the run. Displaying the
error outside `try` fails the run. The process does not abort.

## What this is not

Package `MANIFEST.json` `abi` / `value_abi` is the #5698 artifact contract.
`aura pkg call` does not call `aura_ext_init`. Unload, hot swap, and an f32
`c-view` kind stay on their own issues. `std/crypto` is not this verifier.
