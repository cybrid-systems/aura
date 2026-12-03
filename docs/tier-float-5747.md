# #5747: float loops in the per-binding native tier

Status: the tier snapshot accepts `ConstF64` and `Div` (the float
literal and quotient) and the `ScalarFn` entry accepts boxed-float
arguments and results. A float tail self-call stays in one native frame
(#5174); the accumulator lives in the JIT's raw-double shadow and is
boxed only at the tagged call boundary.

The path is the same per-binding tier as #4682/#5491: a hot top-level
define or named-let loop is snapshotted, the worker compiles it, and the
entry guard falls back to the interpreter on any mismatch. There is no
mid-function deopt in this route.

## Probe

```lisp
; named-let loop with a float accumulator
(set-code "(define (sumf n)
             (let loop ((i 0) (acc 0.0))
               (if (< i n) (loop (+ i 1) (+ acc 0.25)) acc)))")
(eval-current)
(display (sumf 2000000))

; top-level define, float literal + quotient in a tail self-call
(set-code "(define (f n x)
             (if (<= n 0) x (f (- n 1) (/ (+ x 0.5) 2.0))))")
(eval-current)
(display (f 2000000 0.0))
```

Measured with `AURA_TIER_JIT_SYNC=1`, fresh process, min of two/three
runs on OrbStack Linux aarch64 (same host shape as
`docs/shape-profile-5491.md`).

| probe | tier off | tier on | speedup |
|---|---:|---:|---:|
| float named-let, 2,000,000 iterations | 1.173 s | 0.097 s | 12.1x |
| float tail self-call, 2,000,000 (add) | 1.091 s | 0.093 s | 11.8x |
| float tail self-call, 2,000,000 (div) | 1.332 s | 0.188 s | 7.1x |
| int non-tail, 100,000 (depth > 2048) | 0.061 s | 0.070 s | 0.87x |

The last row is the known worst case: a non-tail recursion deeper than
the 2048 native-frame ceiling deopts once, the tier retires that body,
and the interpreter finishes the call. It is within 15% of tier-off and
does not retry native at every level. Shallow non-tail recursion still
runs natively (e.g. 2000 calls of `(sum 100)`: 0.117 s -> 0.028 s).

## Correctness

- `tests/python/test_regression.py::test_tier_jit_float_self_call_5747`
  asserts the float define queues + compiles and matches tier-off.
- `tests/suite/issue_5116_named_let_reentrant.aura` adds the 2M float
  named-let accumulator (tier on and off).
- `tests/suite/tier_jit_fib_rebind_4682.aura` adds a 10,000-deep
  non-tail sum that crosses the native-frame ceiling.
- Manual checks: `inf`, `nan`, `+0/-0`, int/float mixed arguments and
  a string entry mismatch all print the same with the tier on and off.

## Caveats

- A recursive self-call still crosses the tagged `ScalarFn` boundary, so
  the accumulator is reboxed once per call. The arithmetic and induction
  inside the body stay unboxed; the measured speedup includes that cost.
- `PrimCall` is still outside the pure subset, so a float body that
  calls `sqrt`/`sin` and friends stays interpreted. That is a separate
  follow-up (the #5749 list/cell and primitive surface).
- `AURA_TIER_JIT=0` gates this hook as well as the TW and define-tier
  paths.
