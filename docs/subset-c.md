# The no-runtime C subset (#5574)

`aura --emit-c --no-runtime` compiles a statically typed subset of Aura to
plain C17: no GC, no boxing, no `libaura_rt`, no `malloc`. The output is an
ordinary `.c`/`.h` pair that a C or C++ project, a firmware image or a
kernel module can build with its own compiler. The same source still runs in
the interpreter through `lib/std/csub.aura`, which is how the differential
tests compare the two (#5582).

This page is the spec (#5575), the diagnostics (#5576), memory (#5577), the
C ABI (#5578, #5579), freestanding output (#5580), runtime interop (#5581),
traceability (#5629) and the MISRA rule subset (#5628). Examples live in
`examples/subset_c/` (#5583, #5630).

```sh
aura --emit-c --no-runtime prog.aura prog.c    # prog.c prog.h prog.map.json
aura --emit-c --no-runtime --check-only prog.aura
aura --emit-c --no-runtime --freestanding prog.aura prog.c
aura --emit-c --no-runtime --bridge ./libprog.so prog.aura prog.c   # + prog.bridge.aura
aura --emit-c --no-runtime --prefix mb_ prog.aura prog.c   # mb_ on exports and structs
aura --emit-c --no-runtime --error-format=json prog.aura prog.c
```

`--no-line` drops the `#line` directives. On any rule violation the command
prints every diagnostic (up to 50; the summary line counts all of them,
`(60 violation(s), the first 50 shown)`), exits 1 and writes nothing: a file
is either entirely in the subset or not compiled. With
`--error-format=json` every stderr line is a JSON object, the last one
`{"kind":"summary","violations":N,"shown":M,...}`. There is no silent fallback
to the runtime path.

The same file also runs in every execution mode (#5766): `aura prog.aura`,
`aura --jit prog.aura` and `aura --ir prog.aura` give the same values
(tests/python/process/test_loaded_macro_modes.py checks the corpus and the
examples). `--emit-c` / `--emit-binary` *with* the runtime do not take
subset files: std/csub's forms are `defmacro`s, which expand at run time and
have no IR, so those commands stop before running anything with
`error: cannot emit C with the runtime: 'c-sig' is a defmacro ...`. Use
`--emit-c --no-runtime` for C.

## Writing subset code

A subset file is plain Aura that requires `std/csub`:

```scheme
(require "std/csub" all:)

(c-struct Vec2 (x Float) (y Float))

(c-sig norm1 ((ConstPtr Vec2)) -> Float)
(define (norm1 v) (+ (abs (Vec2-x v)) (abs (Vec2-y v))))

(c-sig sum-to (Int) -> Int)
(define (sum-to n)
  (let loop ((i 0) (acc 0))
    (if (> i n) acc (loop (+ i 1) (+ acc i)))))

(c-export norm1 sum-to)
```

* `(c-sig name (ParamType ...) -> ReturnType)` gives every function its C
  signature; the `define` that follows is ordinary Aura. The `(: x T)`
  annotations cannot spell pointer or array types, which is why the
  signature is separate.
* `(c-struct Name (field Type) ...)` defines a C struct, a zeroing
  constructor for the interpreter, and the accessors `Name-field` and
  `set-Name-field!`.
* `(c-export f ...)` makes functions part of the C API; everything else is
  `static`. `(c-export-runtime f ...)` additionally makes them callable from
  the Aura runtime (see [Interop](#interop)).
* Top-level `(define name literal)` with an Int, Float or Bool literal is a
  compile-time constant.

### Types

| Aura | C | Notes |
| --- | --- | --- |
| `Int` | `int64_t` | Aura's 62-bit fixnum: values stay in [-2^62, 2^62-1] |
| `Float` | `double` | IEEE-754 binary64 |
| `Bool` | `aura_sub_bool` | `_Bool` in C, `bool` in C++ |
| `Void` | `void` | return type only |
| `(Ptr T)` | `T *` | never NULL inside the subset (trap 5 on a NULL field read) |
| `(ConstPtr T)` | `const T *` | writes through it are S020 |
| `(Array T N)` | `T[N]` | only as a struct field or behind a pointer (`alloc`) |
| `Region` | `aura_sub_region *` | parameter type only |
| `(Fn (T ...) R)` | function pointer (`aura_sub_fn_...` typedef) | no captures; in an exported or `c-extern` signature it is a C callback, and the header declares its typedef (#5770) |
| `Name` (a `c-struct`) | `struct Name` | by pointer only, never by value |
| `U8` `U16` `U32` | `uint8_t` `uint16_t` `uint32_t` | storage only (#5770): a struct field or an array element |
| `I8` `I16` `I32` | `int8_t` `int16_t` `int32_t` | storage only; see below |
| `U64` | `uint64_t` | native 64-bit unsigned value |
| `I64` | `int64_t` | native 64-bit signed value |

The fixed-width types describe memory, not values. A field or element of
one reads as `Int`; storing an Int outside the type's range is an error in
the interpreter and trap 1 in C (no silent truncation). Anywhere else (a
parameter, a return type, `alloc r U8`) they are S006. A struct of them
has the C layout of the hand-written struct, so `(Array U8 256)` is 256
bytes, not 2 KiB.

### Expressions

`if`, `cond`, `when`, `unless`, `begin`, `and`, `or`, `not`, `let`, `let*`,
named `let` (compiled to a C loop; every recursive call must be a tail call),
`set!` on Int/Float/Bool locals, calls to functions of the same file,
`lambda` only as an argument whose parameter is `(Fn ...)` or as the body of
`with-region`, and these primitives:

* Int/Float: `+ - * < <= = > >= abs min max zero? positive? negative?`;
  Int only: `quotient remainder modulo even? odd?`; Float only: `/`.
* Bits (Int only, #5770): `bitwise-and bitwise-ior bitwise-xor` (two
  arguments) and `bitwise-not` work on the two's-complement value, as in
  the interpreter. `(shift-left a n)` is `a * 2^n` for `n` in 0..61 and
  traps 1 when the result leaves the Int range; `(shift-right a n)` is the
  arithmetic (floor) shift for `n` in 0..63. A count outside its range is
  an error / trap 1. Each compiles to one C operation plus its checks.
  Mixing Int and Float is an error (S007); convert with `exact->inexact`
  (or `inexact`) and `float->int` (truncates toward zero).
* Float math (#5770): `sqrt sin cos tan asin acos atan exp log log10 floor`
  `ceil`/`ceiling`, `trunc`/`truncate` (one Float) and `pow` (two), each
  returning a Float, as the interpreter's (which call the same C library
  functions, so results agree bit for bit on one host). The `.c` includes
  `<math.h>` and calls them (link with `-lm`); `--freestanding` output has
  no `<math.h>` and calls `__builtin_sqrt` etc., which GCC and Clang inline
  where the target has an instruction and otherwise turn into a call to the
  libm function the embedder links (MISRA DEV-005). An Int operand is S007
  (convert with `exact->inexact`). `round` is not compiled (the interpreter
  returns an Int or a Float depending on the value); it and other C math
  (`fmod`, `atan2`, `hypot`, ...) are S003 with a hint to declare the C
  function: `(c-extern fmod (Float Float) -> Float "<math.h>")`. A function
  of the file with one of these names is called instead.
* Memory: `(with-region CAP (lambda (r) ...))`, `(alloc r T)`,
  `(alloc r (Array T N))`, `aref aset! alen`, `ptr-ref ptr-set!`, the struct
  accessors.
* Contracts: `(c-assert test)` checks at run time in both the interpreter and
  C (trap 4) and is recorded in the map file.

### Semantics that match the interpreter

* Int arithmetic `+ - *` and negation that leave [-2^62, 2^62-1] are errors
  in the interpreter ("integer overflow", #5558) and trap 1 in C. An Int
  literal outside that range is S006 (the reader would make it a Float).
* `abs`, `quotient` and `float->int` saturate into that range, as the
  interpreter's `abs`, `quotient` and `exact` do; `float->int` of NaN gives
  the maximum, like the interpreter.
* `min`/`max` are the interpreter's `std::min`/`std::max` bit for bit
  (#5763): the first argument wins unless the second compares strictly
  smaller (larger). `(min NaN x)` is NaN, `(min x NaN)` is `x`, and
  `(min 0.0 -0.0)` is `0.0`; Float `abs` of `-0.0` is `+0.0`. A caller that
  must not see NaN checks `(= x x)` before or after.
* A store into a `U8` ... `I32` slot outside its range, and a shift count
  outside its range, are errors in the interpreter and trap 1 in C.
* Division or `modulo`/`remainder` by zero is an error in the interpreter
  and trap 3 in C.
* Index out of range is an error in the interpreter and trap 2 in C.
* Region capacity: `alloc` charges the region with the C sizes and
  alignment (LP64: Int, Float and pointers 8 bytes, Bool 1, structs and
  arrays as laid out in the header), so an exhausted region is an error
  (`trap 7`) in the interpreter and trap 7 in C at the same call.

### Known differences

* Float formatting differs (the interpreter prints `2.0`, a C program prints
  what its `printf` format says); the tests compare values, not text.
* A trap ends the C program (or calls the embedder's handler); in the
  interpreter an error is a value that `try` can catch. Through the runtime
  bridge a trap is a catchable error too (see [Interop](#interop)).

## Rules and diagnostics

Every diagnostic is `file:line:col: error[Sxxx title]: message`; with
`--error-format=json` it is the #5240 object with message `"[Sxxx title]
..."` and a suggestion pointing at the rule below. Rule ids are stable.

<a id="S001"></a>**S001 syntax** malformed subset form (an empty body such as `(define (f))`, a wrong `cond` clause).
<a id="S002"></a>**S002 forbidden-form** a form that needs the runtime: `eval`, `spawn`/fibers/channels, `call/cc`, self-modification (`mutate:*`), I/O, macros.
<a id="S003"></a>**S003 unknown-name** a name that is neither a local, a subset primitive nor a function of this file.
<a id="S004"></a>**S004 missing-signature** a function without `c-sig`, a `c-sig` without a `define`, a parameter count mismatch, or a malformed `c-extern`.
<a id="S005"></a>**S005 dynamic-type** `Any` or an unknown type name.
<a id="S006"></a>**S006 type-mismatch** an expression of the wrong type; Int literal outside the fixnum range.
<a id="S007"></a>**S007 implicit-coercion** mixing Int and Float, or `/` on Int.
<a id="S008"></a>**S008 heap-object** a runtime heap type (`String`, `Symbol`, `List`, `Pair`, `Vector`, `Hash`) in a type, or a string, symbol or quoted-list literal. Calling a heap primitive (`car`, `string-length`, `vector-ref`, ...) is S002.
<a id="S009"></a>**S009 closure** a lambda that captures locals, escapes, or is applied immediately.
<a id="S010"></a>**S010 region-escape-return** a pointer into a region that ends when the function returns is returned.
<a id="S011"></a>**S011 region-escape-scope** a pointer leaves its `with-region` (as its value or through a loop variable).
<a id="S012"></a>**S012 region-escape-store** a pointer is stored into an object that may outlive the pointer's region.
<a id="S013"></a>**S013 pointer-rebind** `set!` on a pointer, region or function variable.
<a id="S014"></a>**S014 region-use** `alloc` without a Region, a malformed `with-region`, a Region returned or stored.
<a id="S015"></a>**S015 non-tail-loop** a call to a named `let` loop that is not in tail position.
<a id="S016"></a>**S016 c-abi** an export whose C name is invalid or reserved, an unknown export, or a `c-prefix`/`--prefix` that does not start a valid non-reserved C name.
<a id="S017"></a>**S017 runtime-boundary** a `c-export-runtime` function whose signature is not Int/Float only.
<a id="S018"></a>**S018 top-level** a top-level form other than `require`, `c-struct`, `c-sig`, `c-extern`, `define` of a function or literal constant, `c-prefix` and exports; a file without `(require "std/csub" all:)` (it could not run in the interpreter); a `require` of a missing, cyclic or non-compiling subset file, or of a std module other than std/csub (#5770).
<a id="S019"></a>**S019 struct-definition** a struct containing itself by value, a duplicate field, a struct or field whose C name is invalid or reserved.
<a id="S020"></a>**S020 const-write** a write through `ConstPtr`.
<a id="S021"></a>**S021 arity** wrong number of arguments.
<a id="S022"></a>**S022 region-capacity** a region capacity that is not a literal or constant in 1..1048576; allocs that run on every entry (outside branches, loops and lambdas) that cannot fit the capacity; region buffers over `--max-stack` along a call chain, or a recursion whose levels each put region buffers on the stack.
<a id="S023"></a>**S023 aggregate-copy** a struct or array used by value.

## Modules and C functions

A subset file can call C and use other subset files (#5770):

```scheme
(require "std/csub" all:)
(require "./geom")                       ; another subset file
(c-extern hal-ticks () -> Int "hal.h")   ; a C function, declared by hal.h
(c-extern clamp (Int) -> Int)            ; no header: the .c gets a prototype
```

* `(c-extern name (T ...) -> R ["header.h" | "<header.h>"])` declares a C
  function. Its C name is the export spelling of `name` (`hal-ticks` is
  `hal_ticks`; no prefix). Parameters are Int, Float, Bool or pointers
  (S023 for a struct by value) or `(Fn ...)` callbacks; the result is
  one of those or `Void`. The `.c` includes the header, or declares
  `extern R name(T ...);` when there is none. The stack budget (#5771)
  counts a C function as 0 bytes of region buffers.
* In the interpreter a c-extern function calls an Aura stand-in that the
  test or driver binds: `(csub-bind-extern! 'hal-ticks (lambda () 1000))`.
  An unbound one is an error that says so.
* `(require "./geom")` reads `geom.aura` beside the requiring file, which
  must itself be a subset file. Its exported functions and its structs
  (with their accessors) are usable here; the header includes `geom.h`
  and does not redefine its structs, so two modules with their own
  `c-prefix` can share a struct type in one translation unit. Each file
  compiles on its own (`aura --emit-c --no-runtime geom.aura geom.c`) and
  the objects link together; the callee module's stack bound counts toward
  the caller's. A missing file, a cycle, a module with violations (the
  first is quoted) and a std module other than std/csub are S018.
* `examples/subset_c/modules/` (geom, track, hal.c) is compiled, linked and
  compared with the interpreter by `tests/python/process/test_subset_c_modules.py`.

## Device registers and callbacks

For firmware (#5770 step 3):

```scheme
(mmio-write32! (+ base CR) (bitwise-ior (mmio-read32 (+ base CR)) 13))
(mmio-write8! (+ base DR) b)
(mmio-read16 (+ base RXCNT))
```

* `(mmio-read8 a)`, `(mmio-read16 a)`, `(mmio-read32 a)` return the register
  at Int address `a` as an Int; `(mmio-write8! a v)`, `mmio-write16!`,
  `mmio-write32!` store one. In C each is exactly one volatile load or store
  (`*(volatile uint32_t *)(uintptr_t)a`), so the compiler neither drops nor
  merges them, and a read whose value is unused is still performed. An
  address below 0 or not aligned to the width traps 2; a value that does not
  fit the width traps 1. The integer-to-pointer cast is MISRA R11.4/R11.6
  (advisory), which `scripts/subset_c_misra.py` does not scan.
* In the interpreter the registers are a simulated little-endian byte
  memory, so the same driver runs against a model:
  `(csub-mmio-on-read! addr (lambda () value))` makes a register act (a
  status bit that sets after some polls), `(csub-mmio-on-write! addr
  (lambda (v) ...))` sees stores, `(csub-mmio-reset!)` clears all.
* Callbacks: an exported function may take a `(Fn (T ...) R)` parameter,
  and so may a `c-extern` function. The header declares the function-pointer
  typedef (`typedef void (*aura_sub_fn_ii_v)(int64_t, int64_t);`; the name
  spells the signature and is guarded, so two modules can both declare it).
  C passes any function of that type; the subset passes one of its own
  functions or a non-capturing lambda, which the board's C may keep and call
  later (an interrupt handler). The stack budget (#5771) does not see into a
  C callback, as with any C function.
* `examples/subset_c/mmio/` (uart.aura, board.c) runs on a host array in C
  and on the model in the interpreter and must print the same values;
  `tests/python/process/test_subset_c_mmio.py` also checks the traps, the
  `--freestanding` object and the MISRA gate.

## Memory: regions

There is no heap. `(with-region CAP (lambda (r) body ...))` declares a
`_Alignas(16) unsigned char buf[CAP]` on the C stack and a bump allocator
over it; `(alloc r T)` returns zeroed storage, aligned for `T`, and traps 7
when the buffer is full. Everything in the region dies when the
`with-region` form ends; nothing is freed piecemeal.

The capacity is a compile-time constant, so the checker sums the allocs
that run once on every entry (straight-line code: arguments, `let`/`begin`
bodies, nested `with-region` bodies; not `if`/`cond`/`when`/`unless`
branches, `and`/`or` tails, loop bodies or lambdas) with the same alignment
rule as `aura_sub_alloc` and reports S022 when they cannot fit: such a
function would trap on every call.

### Stack budget

Region buffers are the large stack objects of subset code. For every
function `prog.map.json` records `region_bytes` (the sum of its own
`with-region` capacities; sibling blocks may or may not share a stack slot,
so the sum is the safe bound), `region_bound` (the worst case along any call
chain: direct calls, lifted lambdas, and for a call through a function
value every function whose address is taken; `null` when a recursion puts
region buffers on the stack at every level), `stack_bound` (`region_bound`,
but `null` as soon as a chain recurses) and `recursive`.

`--max-stack BYTES` turns the bound into a check: a function whose
`region_bound` exceeds BYTES, or a recursion that carries region buffers, is
S022 at the function (`'scratch' is recursive (scratch) and every level puts
1048576 bytes ...`). With `--freestanding` the budget defaults to 8192
bytes; `--max-stack 0` turns it off. The bound counts region buffers only:
call frames and spills come from the C compiler (`-fstack-usage` writes a
`.su` file whose lines the `#line` directives point back at the `.aura`
source).

The checker tracks which region every pointer comes from (its provenance):

* a pointer into a `with-region` cannot be its value, be returned, or be
  bound to a loop variable that outlives it (S010, S011);
* a pointer can be stored into an object only when it comes from the same
  region or a longer-lived one (S012); objects behind different parameters
  count as unrelated, so a function cannot link a parameter's object into
  another parameter's region;
* pointer variables are bound once (S013), so their provenance cannot change.

A caller passes memory in by pointer or as a Region it initialised with
`aura_sub_region_init(&r, buf, sizeof buf)` (buf aligned to 16).

## C ABI

* Exported names: `-` becomes `_`; a name that is still not a C identifier
  or is reserved (`valid?`, `int`) is S016. Internal functions are
  `static aura_fn_*`. Struct fields follow the same rule (`has-next` ->
  `has_next`). Reserved (#5765): C17/C23 and C++ keywords; any name with
  `__`, `_` plus an upper-case letter, or the `aura_` prefix; standard
  macros and types (`NULL`, `errno`, `offsetof`, `INT64_MAX` and the other
  `<stdint.h>`/`<limits.h>`/`<float.h>` limits, `size_t`, `uint8_t` and the
  other `[u]int*_t`, `va_list`, `FILE`, ...); and, for exports and struct
  names (not fields), standard library functions (`abort`, `exit`,
  `malloc`, `memset`, `memcpy`, `printf`, `sqrt`, ...). A field may be called
  `time`; an export may not.
* `(c-prefix mb-)` (or `--prefix mb_`, which wins over the form) puts `mb_`
  in front of every exported function and struct typedef, so two modules
  that both export `crc16` or define `Frame` link into one program and their
  headers can be included in one translation unit. Field names are not
  prefixed.
* An exported function that the module also calls itself is compiled as
  `static aura_fn_*` with a thin exported wrapper (#5765). The module's own
  calls go to the static body, so a same-named symbol elsewhere in the
  program (an old C function, an executable that interposes a shared
  library symbol) cannot change the module's behaviour.
* The header is self-contained (`stddef.h`, `stdint.h`), has `extern "C"`
  for C++, and declares every exported function with its `c-sig` as a
  comment.
* Struct layout is plain C layout. The `.c` file has `_Static_assert`s for
  size, alignment and every field offset on LP64 targets, and the map file
  records the same layout, so a hand-written header that disagrees is caught
  at compile time.
* Pointers received from C must not be NULL; a NULL pointer field read
  inside the subset traps 5.
* Traps: 1 Int overflow, 2 index out of range, 3 division by zero, 4
  `c-assert`, 5 NULL pointer, 7 region capacity (6 is reserved). Hosted
  output calls `abort()` unless the embedder defines `AURA_SUB_USER_TRAP`
  and provides `void aura_sub_trap(int32_t code)`, which must not return.
  `-DAURA_SUB_NO_BOUNDS_CHECKS` removes index checks; it exists for
  sanitizer experiments and is not for production use.

## Freestanding

`--freestanding` output includes only `stddef.h` and `stdint.h`, never
calls libc, and always calls the embedder's `aura_sub_trap`:

```sh
aura --emit-c --no-runtime --freestanding checksum.aura checksum.c
cc -std=c17 -O2 -ffreestanding -nostdlib -fno-stack-protector -c checksum.c
nm -u checksum.o        # aura_sub_trap only
```

The compiler may still emit calls to `memset`, `memcpy`, `memmove` or
`memcmp` for large zeroing or copies (GCC and Clang document this for
freestanding code); a kernel or firmware already provides them. On 32-bit
targets every Int is still `int64_t`, so 64-bit multiply, divide and modulo
become compiler runtime calls (`__aeabi_ldivmod`, `__aeabi_lmul`,
`__aeabi_uldivmod` on Cortex-M; `__divdi3`, `__moddi3`, `__udivdi3` on
riscv32 and i686): link `-lgcc` or compiler-rt (`libclang_rt.builtins`),
which every bare-metal toolchain ships. Region
buffers live on the stack: keep capacities within the target's stack
budget (a Linux kernel stack is 16 KiB on x86-64). See
`examples/subset_c/checksum/README.md` for a kernel module recipe.

## Interop

<a id="interop"></a>
The runtime can call pure C, not the other way round:

* `(c-export-runtime f ...)` plus `--bridge LIB` writes `prog.bridge.aura`,
  which binds each function through `std/ffi` (`c-load`, `c-func` with an
  `"(Int Int) -> Int"` signature). Only Int and Float cross the boundary
  (S017): no region pointer can reach the runtime heap and nothing on the
  runtime heap reaches the subset. Loading the bridge needs the `ffi`
  effect (`aura --grant ffi`).
* A trap inside a bridged call does not end the host process (#5767). The
  bridge calls `aura_sub_bridge_<name>`, a shim that arms a thread-local
  `jmp_buf`; `aura_sub_fail` jumps back to it, and the bridge raises an Aura
  error `subset C trap N: ... in <name>` (N is the trap code) that `try`
  catches, as the interpreter's own error does. Plain C callers of the same
  library never arm it and keep the usual trap (`abort()` or
  `aura_sub_trap`). This uses `<setjmp.h>`, recorded as MISRA deviation
  DEV-004 for `--bridge` output only; `--freestanding --bridge` output keeps
  the plain trap.
* Pure C calling into the runtime (callbacks, boxed values) is not part of
  this version; it needs the runtime and is left to a later issue.

## Traceability

* Every generated statement carries a `#line` directive back to the `.aura`
  file and line, so compiler diagnostics, debuggers and sanitizer stack
  traces name the Aura source: `gcc -g` DWARF line tables list `prog.aura`,
  `addr2line` resolves an exported function to its `define`, and an
  AddressSanitizer report shows `#0 ... in peek prog.aura:7`.
* `prog.map.json` maps each C line to the Aura `line`, `column`, the kind of
  construct (`function`, `arith`, `field`, `alloc`, `contract`, `control`,
  `return`, ...) and the function, lists every function with its C name,
  parameter and return types, contracts (`c-sig` and every `c-assert` with
  line and text), callees and stack figures (`region_bytes`, `region_bound`,
  `stack_bound`, `recursive`; see [Stack budget](#stack-budget)), and every
  struct with its layout.
  `boilerplate` lists the shared helper lines, which have no Aura source.
* With gdb or lldb, `break prog.aura:12` works the same way; the CI image
  ships neither, so the tests check the DWARF line table and sanitizer
  traces instead.

## MISRA C rule subset

<a id="misra"></a>
`scripts/subset_c_misra.py` checks generated code against a fixed subset of
MISRA C:2012 (Amendment 2 / 2023 numbering). It is a project checker, not a
MISRA compliance tool: it does not cover the full rule set and does not
imply certification. The rules were picked because the generator can
guarantee them by construction and a scanner or compiler can check them
without a licensed tool:

* scanned: Dir 4.6, R11.5 (an explicit `(T *)p` or an initialisation
  `T *q = p;` from a name declared `void *`, and the allocator cast), R15.1,
  R15.6, R16 (no `switch` at all), R17.1, R17.2 (call graph, including calls
  through `aura_sub_fn_<signature>` parameters and variables and through any
  `(*name)(...)` function-pointer object, which may reach every function
  whose address is taken, also in a file-scope initialiser), R18.8,
  R19.2, R20.1, R20.5, R20.10, R21.2, R21.3, R21.4, R21.5, R21.6, R21.8,
  R21.10;
* compiler-checked with `-Werror` (GCC 16 / Clang 23 in the CI image):
  R1.1/R1.2 (`-std=c17 -pedantic-errors`), R5.3 (`-Wshadow`), R8.2, R8.4,
  R10.3/R10.4/R10.8 (`-Wconversion -Wsign-conversion -Wfloat-conversion`),
  R11.5 (`-Wc++-compat`: any implicit `void *` to object pointer
  conversion), R11.8 (`-Wcast-qual`), R17.7, R18.8 (`-Wvla`), R20.9
  (`-Wundef`), R2.x (unused).

Not selected: R15.5 (single exit; the generator returns from loop
branches), R15.4 (several `break`s per loop), R14.4 and R12.1, which need
type-aware analysis this script does not do.

Each finding must match `docs/subset-c-misra-deviations.json` (rule, scope,
reason, an accepted review verdict); an undocumented finding fails. The
current deviations: DEV-001 R21.8 (`abort()` in the hosted default trap),
DEV-002 R11.5 (the region allocator's `void *` result), DEV-003 R17.2 (one
recursive test fixture), DEV-004 R21.4 (`<setjmp.h>` in `--bridge` output,
#5767), DEV-005 R21.2 (`__builtin_` Float math in `--freestanding` output,
#5770).

```sh
aura --emit-c --no-runtime prog.aura prog.c
python3 scripts/subset_c_misra.py prog.c prog.h
# from an installed bundle (scripts/tools/bundle.sh ships both files):
python3 "$AURA_HOME/share/subset-c/subset_c_misra.py" prog.c prog.h
```

## Tests

`tests/python/process/test_subset_c.py` runs the negative fixtures
(`tests/subset_c/neg`, exact rule/line/column sets), the differential corpus
(`tests/subset_c/pos` plus the examples: interpreter vs C, also under
ASan/UBSan), the layout, ABI, C++, freestanding, bridge, traceability and
MISRA checks, and the PID golden replay. `./build.py gate` runs this theme
twice, with `CC=gcc` and `CC=clang` (#5764): the generated `.c` emits only
the `static inline` helpers it calls, so `-Wall -Wextra -Werror` (which
includes clang's `-Wunused-function`) is clean under both compilers.

Not in scope for this version: WCET analysis, functional-safety
certification (IEC 61508, ISO 26262, DO-178C) and fixed-point types.


### Native 64-bit integers: U64 and I64

`U64` and `I64` are value types, unlike the storage-only `U8`..`I32`. They
may be parameters, return values, locals, struct fields, array elements and
pointees (`(Ptr U64)`), and `c-sig` / `c-extern` accept them.

* `+`, `-`, `*` and unary `-` wrap modulo 2^64 and never trap.
* `bitwise-and`, `bitwise-ior`, `bitwise-xor` and `bitwise-not` work on all 64 bits.
* `shift-left` and `shift-right` take an `Int` count in 0..63; any other count
  traps 1. `shift-right` is logical on `U64` and arithmetic on `I64`.
* `quotient`, `remainder` and `modulo` are unsigned on `U64` and signed on
  `I64`; a zero divisor traps 3. `quotient` of the most negative `I64` by -1
  wraps to itself.
* `<`, `<=`, `>`, `>=` and `=` compare unsigned on `U64` and signed on `I64`.
* Operands of one operator must have the same type. There is no implicit
  conversion between `Int`, `U64` and `I64`; use the conversions below.

Literals: a `0x` hex literal (up to `0xFFFFFFFFFFFFFFFF`) is `U64`, unless the
context expects `I64` (then it is the same 64 bits as `I64`) or `Int` (then it
must fit the fixnum range). A decimal literal takes the `U64` or `I64` type its
context expects, and a decimal literal above `INT64_MAX` is `U64`. The context
is the parameter, return, assignment, stored field/element, or another operand
of the same operator. A top-level `(define NAME 0x...)` constant is `U64`.

Explicit conversions (a value outside the source range traps 1):

| Form | Meaning |
| --- | --- |
| `(int->u64 x)` | `Int` >= 0, exact; negative traps 1 |
| `(u64->int x)` | `U64` <= 2^62-1, exact; otherwise trap 1 |
| `(int->i64 x)` | exact |
| `(i64->int x)` | `I64` in [-2^62, 2^62-1], exact; otherwise trap 1 |
| `(u64->i64 x)`, `(i64->u64 x)` | reinterpret the 64 bits |
| `(u32->u64 x)`, `(u32->i64 x)` | `Int` in 0..2^32-1, zero-extended |
| `(i32->i64 x)`, `(i32->u64 x)` | `Int` in -2^31..2^31-1, sign-extended (then reinterpreted for `U64`) |
| `(u64->u32 x)`, `(i64->u32 x)` | low 32 bits, as a non-negative `Int` |
| `(i64->i32 x)`, `(u64->i32 x)` | low 32 bits, sign-extended, as `Int` |

FFI: the generated `--bridge` module declares `U64` / `I64` parameters and
results in its `std/ffi` signatures. From Aura, pass a fixnum (a `U64`
argument must be >= 0) or, for values outside the fixnum range, a decimal
string or a `"0x"` hex string. A result in the fixnum range is an `Int`;
any other result is its decimal string, so no bits are lost to a Float.

The interpreter (`aura prog.aura` with `std/csub`) has no 64-bit integer, so
`U64` / `I64` arithmetic is defined for the compiled C subset.
