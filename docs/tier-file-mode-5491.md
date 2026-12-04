# #5491 item 2: file-mode hot defines reach the TW tier

Status: a file-mode top-level define now reaches the per-binding native
tier. The fix is in the source handoff, not in codegen.

## Root cause

The TW tier is keyed by a closure name. Two things blocked file mode:

1. A file define's closure name is often empty (#3681). The hook skipped
   empty names, so a hot file function never reached the tier.
2. The tier's source came from `function_sources_`, keyed by bare name
   across every module. A user file defining `sum` picked up
   `std/math`'s `sum` source (which mentions `signum`), so the
   free-name gate refused with "unresolved free name".

## Fix

- The TW hook now receives the closure's own `FlatAST*` and `StringPool*`.
  `tw_tier_lower_4682_` walks from `body_id` to the owning `Define`
  and unparses that node with the closure's pool. That is the binding the
  closure was created from, not a same-named row from another module.
- When the closure name is empty, the call head (the variable being
  called) supplies the tier key; this is the same name the AOT host-slot
  path already used.

## Probe

```lisp
(define (sum n)
  (if (<= n 0) 0 (+ n (sum (- n 1)))))
(display (let loop ((i 0) (s 0))
  (if (< i 1000) (loop (+ i 1) (+ s (sum 2000))) s)))
```

`AURA_TIER_JIT_TRACE=1 AURA_TIER_JIT_SYNC=1` prints the derived
`(define sum (lambda ...))`, lowers 2 functions, queues
`__tier4682__sum#0` and compiles with `self_lowered=1/1`.

Fresh process, min of three, OrbStack Linux aarch64:

| probe | tier off | tier on | speedup |
|---|---:|---:|---:|
| file-mode 1000 x sum(2000), non-tail | 1.024 s | 0.067 s | 15.3x |

## Coverage and limits

- A non-tail/closure call is the shape the TW tier can intercept. A tail
  self-call is TCO'd inside the walker before the closure hook and does
  not go native through this path; that is a separate walker/TCO
  integration, not a source-binding problem.
- The set-code workspace path is the IR per-binding tier (#5747/#5749),
  not this TW hook.
- `test_tier_jit_file_mode_5491` runs the probe as a real file, checks
  the tier trace and the tier-off/tier-on equality.

## Follow-up: no entry for closures that can never run native (#5760)

The call-head fallback above let every fresh closure reach the hook under
its call-head name: a named-let `loop`, or a per-call lambda. The hook's
map is keyed by closure word and closure ids are never reused, so each one
left an entry and a `TierSlot4682` behind for the life of the service
(about 980 B per `evo:trial`, four `loop` closures each, in the #5662
window). Only the current top binding of a name can run native
(`tw_tier_self_bound_4682_`), so the hook now creates an entry only for
such a closure, and prunes entries whose closure was rebound away once the
map doubles. The `sum` probe above still tiers (0.113 s vs 0.109 s before).
