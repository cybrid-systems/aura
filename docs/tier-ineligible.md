# Tiered JIT refusal reasons and tierable rewrites (#5988)

The tree-walker native tier (`[tier4682]`) names its structural `ineligible`
reason under `AURA_TIER_JIT_TRACE=1`. When lowering produced a candidate job
but the shape gate refused it, the trace now prints the concrete reason
instead of a bare `ineligible`:

```
[tier4682] tw mkp ineligible: zero-self body allocates heap ref (makes_ref)
[tier4682] caller ineligible: Call is not a guarded self-call (callee or argc mismatch)
[tier4682] tw mkvec ineligible: PrimCall outside the pure list-read subset
[tier4682] tw bump! ineligible: sets a nonlocal
[tier4682] tw live-kernel-step ineligible: snapshot refused
```

(`snapshot refused` follows the snapshot's own named line, for example
`Call is not a guarded self-call` or an opcode number.)

## Current accepted shape

A tierable TW body must be self-contained:

- Calls are allowed only as guarded self-calls of the same closure with the
  exact arity. A call to another named procedure is refused
  (`Call is not a guarded self-call`).
- A self-recursive body may allocate pairs (`MakePair`) and use scalar
  arithmetic, local `NewCell`/`CellGet`/`CellSet`, comparisons and the pure
  list-read subset (`pair?`, `null?`, `length`, `list-ref`, `Car`, `Cdr`);
  the #5518 frame root mirror keeps live tagged locals registered. The
  guarded self `MakeClosure` is rewritten to `TopCellLoad`, not an
  allocation.
- A zero-self body must be scalar: `makes_ref` and `zero_self_unsafe` ops
  (`MakePair`, `Car`, `Cdr`, `ConstVoid`, `PrimCall`, `NewCell`/`CellSet`/
  `CellGet`) are refused because a returned pair is not registered in the
  caller's TW frame.
- A `set!` of a binding outside the body's own lambda/let/letrec cells is
  refused before lowering (`sets a nonlocal`).
- Primitives beyond the pure list-read subset are refused
  (`PrimCall outside the pure list-read subset`).
- Macros and other unsupported opcodes are reported with their opcode and
  block number.

## Rewrite patterns for aura-runner hot functions

Keep the mutable/allocating wrapper interpreted and extract a pure scalar
loop that is called often enough to tier:

| runner function | current refusal | tierable rewrite pattern |
| --- | --- | --- |
| `pump!`, `one-step!`, `state-msg` | `sets a nonlocal` (`set! acc`, `player`, `live-st`, `state-full`, ...) | Move the per-step numeric work into a pure define whose state arrives as parameters and whose result is returned (e.g. `(define (tick-pure acc dt phys-dt cap limit) ...)`): no `set!` of top-level cells, and assign the returned tuple back in the interpreted wrapper. |
| `state-msg` | `sets a nonlocal` + non-self calls (`wave-note!`, `state-full-msg`, `state-slim-msg`) | Make the message selection/packing a pure function of its arguments; perform the `set! state-full #f` and side effects in the wrapper. For hot JSON/number formatting keep a scalar helper with no calls to other defines. |
| `live-kernel-step` | `Call is not a guarded self-call` (calls `kernel-note-live!`, `kernel-step-live`, ...) | Inline the hot arithmetic or split out a self-contained kernel helper that only calls itself or uses the allowed primitive subset; keep logging/allocation in the interpreted wrapper. |
| `send-new-chunks` | `Call is not a guarded self-call` (calls `emit-chunks`) | Move chunk encoding into a self-contained helper operating on scalar indices/bytes, or keep it interpreted and tier the hot scalar loop inside it. Self-recursive list builders are tierable via the #5518 frame roots; a zero-self helper that returns a pair is refused because the pair is not registered in the caller TW frame. |

These rewrites preserve results across interpreter / `--jit` / AOT faces.
Verify with:

```sh
AURA_TIER_JIT_TRACE=1 AURA_TIER_JIT_HOT=1 AURA_TIER_JIT_SYNC=1 ./build/aura prog.aura
```

The trace must show `queued as` + `compiled` for the extracted helper and
must print the same output with `AURA_TIER_JIT=0`.
