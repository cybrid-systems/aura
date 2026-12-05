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

Flags are stored on the row:

- `AURA_EXT_PURE` — a later compiler may constant-fold the call. This issue
  does not fold.
- `AURA_EXT_BLOCKING` — a later scheduler (#5702) should offload the call.
  Today the call runs on the calling thread.
- `AURA_EXT_FIBER_AWARE` — the extension will call `wait_fd` itself.
- `AURA_EXT_NO_ALLOC` — the extension promises not to allocate. The runtime
  does not skip a safepoint for that flag yet.

Effect bits (`NETWORK`, `IO_READ`, `IO_WRITE`, `EXEC`) are stored and not
enforced here.

## Host API

`aura_host_api.size` is `sizeof(aura_host_api)` on the host. New fields are
added at the end. The host provides:

- fixnum and float constructors and views, using the process's real float
  pool
- strings and a bytes view of an existing string or of a host-owned copy
- f64 and f32 vector create/view as host-owned buffers (not a `c-view` f32
  kind, and not a first-class bytes type)
- error values
- handles with a C finalizer, closed by `c-close!` the same way as a
  `c-handle`
- `wait_fd` and `offload`

`wait_fd` returns `AURA_EXT_ENOTSUP` until #5702. `offload` runs the
function on the calling thread and returns 0. `examples/aura-ext/demo.c`
exports `adler32`, a fixnum `id`, and a `BLOCKING` `sleep_ms` that calls
`nanosleep` in the caller. It does not overlap fibers.

String and byte view pointers are valid until the next host call on this
thread.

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
