# Partial Tracing evaluation for Aura native/FFI roots (#6295)

Status: **evaluation only — default do not land concurrent deferred partial tracing.**

## Question

[PLDI 2026 Concurrent Deferred Partial Tracing](https://pldi26.sigplan.org/details/pldi-2026-papers/67/Revisiting-Partial-Tracing-for-Safe-Efficient-and-Concurrent-Garbage-Collection-in-) targets languages without compiler safepoints: root reference counts, local tracing, phase negotiation, hazard pointers. Should Aura adopt it?

## Aura context

Aura's primary mutator already has safepoints and an incremental STW-sliced collector (Idle → RootScan → Marking → Remark → Sweeping) with SATB. Pain points that *look* similar to the paper's setting are narrow:

| Root class | Today | Partial-tracing fit |
|---|---|---|
| Interpreter / JIT fiber stacks | Safepoint + root snapshot | Poor — already covered |
| RequestArena frames | Pop reclaim + promotion | Iso-style isolation (#6292) is the better fit |
| `codec_inflight_roots` / FFI decode | Explicit root registry (#5294) | Medium — lifetime is local, but already registered |
| C++ helper threads without safepoint | Must publish roots or avoid Aura heap pointers | Medium — hazard pointers could help |

## Recommendation

1. **Do not** replace the incremental SATB collector with concurrent deferred partial tracing.
2. **Do** keep native roots on the explicit `RootProvider` / registry path (#6135).
3. **Only revisit** if a concrete native thread must hold Aura heap pointers across long non-safepoint regions *and* root-registry overhead shows up in profiles. A minimal prototype would be hazard-pointer protected `codec_inflight` slots, not a new heap tracer.
4. Absorb the paper's useful *goal* (bounded work for roots that the compiler cannot see) into #6294's constant-cap / overflow-conservative paths instead.

## Decision

Close #6295 as "won't implement full design; documented". Track any future hazard-pointer prototype as a new issue with a measured hotspot.
