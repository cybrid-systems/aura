# Native value ABI (#5746)

This is the frozen calling-convention note for the #5491 A route. The
**bit layout is not new**: it is ABI 4 in `lib/aura_value_abi.h`. This
document fixes the native call convention layered on top of that layout,
so the per-binding tier, the whole-module JIT/AOT backend and
`aura_ext` can share one ABI.

Status: the type aliases and the tagged call check are in
`src/compiler/native_value_abi.h` and
`test_fiber_concurrent_unit_batch`. The current tier still uses its
`ScalarFn` fixnum/bool specialization; no new call site may use it.
Float/cell codegen is #5747 / #5749.

## The word

```c
typedef int64_t aura_value_t;   /* already the EvalValue tagged word */
```

| bits | meaning |
|---|---|
| bit 0 = 0 | fixnum, payload `v >> 1` |
| low 2 = 01 | ref (pair/closure/cell/vector/hash/string/... pool index) |
| low 2 = 11 | immediate: `(payload << 8) | (kind << 2) | 3`; kinds 0/1/2 = #f/#t/void, 4..7/11..63 = inline float (#6049), 8 = pooled float, 9 = boxed string, 10 = symbol |

The source of truth stays `lib/aura_value_abi.h`. Issue #6049 adds inline
float immediates in the previously unassigned immediate kinds (exact IEEE
bits for `low3==0`, and `low3==1` with `high5<25`); kind 8 keeps the legacy
float-pool index. Every previously valid ABI-4 word keeps its bits, so the
numeric `AURA_VALUE_ABI` stays 4 while the immediate kind space is now fully
assigned. Changing any existing layout requires bumping `AURA_VALUE_ABI`
and updating that header first.

## General signature: tagged

```c
typedef aura_value_t (*NativeValueFn)(const aura_value_t* args,
                                      uint32_t argc);
```

This is the **default for new native code** and the only signature that
may carry a ref. `args` is borrowed for the call; a callee that retains a
ref needs the native-frame root publication of #5749.

The boundary is a bit copy, not a conversion: `EvalValue::val` is
already the ABI-4 word. Fixnum, bool, float, string and symbol immediate
values cross without allocation. The conversion tax the issue warns
about must not appear inside a native loop; it belongs at the
interpreter/native boundary.

## Optional unboxed specializations

```c
typedef int64_t (*NativeIntFn)(const int64_t* args, uint32_t argc);
typedef double  (*NativeDoubleFn)(const double* args, uint32_t argc);
```

These are entry-guard-selected fast paths (#5748), not a second value
representation:

- all args must be proven by the guard (fixnum, or float);
- no refs / cells / strings cross an unboxed signature;
- a mismatch returns the whole call to the interpreter; there is no
  mid-function deopt in the A route;
- the tagged signature remains the fallback and the common ABI.

The native header in `src/compiler/native_value_abi.h` defines these
aliases and static-asserts the ABI version and the 64-bit width.

## Relationship to the current tier

`ScalarFn` (int64 flat, fixnum/bool only) is the legacy per-binding
shape. It is not the default for new code:

- the existing fixnum/bool native path keeps working through its current
  specialization until it is migrated;
- new native entry points use `NativeValueFn`;
- a tagged test call is in `test_fiber_concurrent_unit_batch`;
- the integer named-let C++ fast path (`try_named_let_int_loop_5066`)
  stays untouched and must not become slower.

## JIT / AOT / FFI

- **JIT (`--jit` and the per-binding tier)**: the compiler emits calls
  using the same tagged definition; an unboxed body is selected only by
  the entry guard.
- **AOT-C**: the emitted preamble already includes
  `AURA_VALUE_ABI_TEXT` from `aura_value_abi.h`; exported functions use
  the same tagged word.
- **`aura_ext` / `libaura_rt`**: use ABI 4; do not introduce a third
  encoding. #5699 owns the extension-side wrapper.

## Out of scope / interfaces left for later

- **Entry guard** (#5748): checks tags, arity and the self/closure word;
  failure = run the whole function on the interpreter. This note does
  not implement the guard, only fixes the signatures it checks.
- **Native-frame stack roots** (#5749, #5736, #5739): a ref held in a
  native frame needs a stack map or shadow stack and the unified write
  barrier. The tagged word alone is not a root.
- **Mid-function deopt / OSR** (#5750, B route): explicitly not part of
  the A route. The backend may add it once the whole-module compiler is
  reused; the per-binding tier must not grow a second deopt mechanism.

## Migration exit criteria

1. New native entry points use `NativeValueFn` (or a guarded unboxed
   signature); no new `ScalarFn` call sites.
2. The fixnum/bool path is either ported to the tagged convention or
   clearly labelled as a specialization with a removal condition.
3. A tagged native call and an interpreter call agree on fixnum, bool,
   float, string and symbol words (see the unit check added with this
   note).
4. No conversion is inserted in a hot native loop; conversions happen
   only at the entry/exit boundary.

## Entry guard contract (#5748)

The guard is implemented in `native_value_abi.h` as:

```c
enum class NativeArgKind { Tagged, Fixnum, Float };
enum class NativeEntryStatus { Ok, Arity, ArgTag, SelfWord, DeoptArmed };
NativeEntryStatus native_entry_check(args, kinds, expected_argc, self_ok,
                                     deopt_armed);
```

- `kinds[i]` describes `args[i]`; `Tagged` accepts any ABI-4 word
  (including a ref), `Fixnum`/`Float` are the unboxed specializations.
- Check order: outer-deopt host, arity, tags, self/closure word.
- Any non-`Ok` result is the caller's whole-function interpreter
  fallback. No native state is published, and there is no mid-function
  deopt or OSR in the A route.
- The status enum is the stable interface B can reuse when the
  whole-module backend adds mid-function guards; B must not require a
  different calling convention.
