# #5750: B route design note — scheduling vs compilation

Status: design tracking (design-needed). No B-route code is enabled by
this note. A-route work (#5745–#5749) continues in the per-binding tier.

## Responsibility split

- **Per-binding tier: scheduling only.** It decides when a binding is hot,
  which function in the binding's IR module to compile, and when to retire
  a compiled body. It owns no code generator and no deopt machinery.
- **Whole-module backend: compilation.** The same compiler that `--jit`
  already runs lowers the module (including closures and cross-function
  calls). The tier hands it a module + entry-function selection and gets
  back a callable body.
- **Deopt: one place, in the backend.** Mid-function guard failure,
  frame-state recovery and OSR belong to the backend. The per-binding
  tier must not grow a second deopt contract.

## Interfaces reused from A

- **Value representation:** ABI-4 tagged word (`lib/aura_value_abi.h`);
  unboxed int/double signatures are entry-guard selections, not a second
  representation.
- **Entry guard:** `NativeArgKind` / `NativeEntryStatus` /
  `native_entry_check` from `src/compiler/native_value_abi.h`. B adds
  mid-function guards behind the same status vocabulary; it must not
  change the call convention.
- **Native frame roots:** the per-frame tagged-slot shadow array and
  `aura_pair_roots_push/pop/scan_all` used by #5518/#5749. B reuses the
  scanner; it does not introduce a per-binding root format.
- **Write barrier:** the unified flag word / SATB slow path (#5736).
  Native reference writes go through it; construction-time writes are
  exempt under the same rules as the interpreter.

## Trigger conditions

B implementation starts only when all hold and a maintainer confirms:

1. The tagged ABI is stable and adopted (or explicitly mapped) by JIT,
   AOT-C and `aura_ext`; #5746 is the anchor.
2. The shape profile shows multi-function / cross-function calls are a
   major remaining hot bucket that the single-function tier cannot cover.
   #5745 is the baseline.
3. The entry-guard interface is frozen well enough that a backend
   mid-function deopt can be added without changing the caller contract.
4. #5749's root/barrier interface is usable by the backend (the list/pair
   slice already uses it).

Until then: A-route specializations (float, list/pair, then cell) remain
the active path; B stays design-only.

## Non-goals for this note

- No whole-module wiring, no B code on main.
- No moving deopt into the per-binding tier.
- No replacement of the integer named-let C++ loop
  (`try_named_let_int_loop_5066`) without a new benchmark.

## Migration sketch (for when B starts)

1. Build the compilable unit: a define's IR module (entry + closures) or
   the whole workspace module; resolve the "eval-current lowers one
   `__top__`" problem on the backend side instead of re-doing the
   workspace re-lowering that was reverted.
2. Compile with the existing whole-module path. Keep the per-binding tier
   as the hotness/invalidation scheduler; it stores only the published
   entry pointer and metadata.
3. Route calls through the current dispatch seam. A guard failure resumes
   the interpreter frame from the backend's state; the tier records the
   retirement and re-arms only on a new publication.
4. Prove: multi-function/closure corpus differential against IR, forced
   deopt mid-body, and the aura-runner multi-function hotspots from
   #5745's table.

## Current evidence (2026-12-03)

- #5745 profile: list/pair is about two thirds of `step`; multi-function
  refusals (12) and the 31% outer driver still need B.
- #5747: float loops in the tier, 12.1x on a 2M named-let; #5748 froze
  the entry guard contract; #5749 list/pair slice runs 6.3x with the
  native frame root mirror and survives the allocation-seam GC.
- A-route gaps that B does not have to solve: general mutable-cell writes
  and the remaining primitive surface.
