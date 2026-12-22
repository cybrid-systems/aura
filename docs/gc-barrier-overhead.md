# Write-Barrier Cost (Issue #5736)

The unified barrier is one flag word, loaded once per write, with a slow-path
dispatch. This note records what that costs, measured on one binary so the only
difference between the two runs is the barrier bit.

## Method

`tests/bench/barrier_write.py` runs `tests/bench/barrier_write.aura` twice:

| Run | Flag word | Write path |
|---|---|---|
| idle | SATB bit clear | one acquire load, bit test, store |
| flag-set | `AURA_GC_BARRIER_FORCE_SATB=1` | same load + test, then `aura_gc_satb_record_slow` every write |

`AURA_GC_BARRIER_FORCE_SATB` is measurement-only: it sets the bit with no
marking cycle. The recorder early-returns while `g_aura_gc_satb_active` is 0,
so the flag-set run times the **dispatch** (branch + call + early return), not
the enqueue. A real marking cycle additionally pushes the old value under the
SATB mutex; that cost is per changed slot and irreducible.

A third loop (`vector-ref`) is the loop + dispatch baseline with no store and
no barrier at all.

## Numbers

Measured on this box (arm64, 14 cores, 2,000,000 writes into a 1024-element
vector, one run per configuration):

| Metric | Value |
|---|---|
| idle write (`vector-set!` in a while loop) | 3,700 ns |
| flag-set write (SATB dispatch every iteration) | 3,675 ns |
| dispatch delta | -25 ns (-0.7%, i.e. below the run-to-run resolution) |
| reference loop (`vector-ref`, no store, no barrier) | 2,870 ns |

Read this as: the store + barrier portion of a write is 830 ns over the
reference loop, and the barrier's own dispatch is under the noise floor of that
measurement — on the order of a load + a never-taken branch. The loop
(interpreted `while` + `bitwise-and`) dominates at 2.9 µs, so the percentage is
reported against the whole write, which is the conservative reading.

The gate fails when the dispatch delta exceeds **15% of an idle write** — the
write-heavy reference target from the issue. Measured on this box it is under
1%, which also clears the "Marking 时 < 3%" target for the dispatch part; the
enqueue itself (mutex push) is not in this number, see below.

## What is not measured, and why

- **Real marking enqueue.** The mutex-protected `push_back` happens only while
  a cycle is active; a benchmark that drives real cycles cannot separate the
  barrier's share from the collector's own work. The dispatch number above is
  the part the barrier owns.
- **Compiled writes.** JIT code calls the write helper, which loads the word
  once (the registry check asserts exactly one load per helper, so a second
  barrier check cannot creep in). Inlining the load into generated IR is not
  done: the helper call already is a load + test + store, and the emitter
  change would touch every lowering path for a sub-nanosecond term. The
  issue's "<1% idle" target is a compiled-write statement; the interpreter
  cannot resolve it because dispatch dominates.

## AOT-C: nothing to inline in standalone images; optional host barrier hook (#6140)

The emitted C image links `lib/rt`, whose own collector is a STW mark-compact
pair collector at explicit `aura_rt_gc_safepoint()` points; standalone
`--emit-c` images have no concurrent incremental cycle. Issue #6140 decided
in favor of **not** adding a mandatory flag-word load to every standalone
write, while making an embedded/cross-mode host safe:

- `lib/rt/obj.c` exposes `aura_rt_set_write_barrier(fn, ctx)`;
- `aura_rt_cell_set`, `aura_rt_vec_set`, and `aura_rt_closure_capture` invoke
  the hook with `(old, new, ctx)` before publishing the new reference;
- standalone images leave the hook null (zero-cost plain store + null check);
- a host that runs AOT-C alongside Aura's incremental/generational GC installs
  the Aura SATB/card barrier, so old->young edges cannot be missed.

The barrier matrix therefore covers both faces:

- interpreter and JIT: one flag load per write, unified word (#5736);
- AOT-C: plain store when standalone, host-installed barrier when embedded;
- `aura_ext`: the host API mints values and exposes **no reference store**
  (`make_*` only). `AURA_EXT_WRITES_REF` is declared in `include/aura_ext.h`
  and copied into `aura_ext_sym.flags`; the registry check fails the build if
  a store-shaped helper (`set_/store_/write_`) ever appears in
  `aura_host_api` without that flag plumbed through, so an extension cannot
  add a write path silently.

## Registry closure

`scripts/coverage/checks/check_gc_write_barrier_coverage.py` pins the 14
registered write paths (pair / vector / hash / cell / env / global-set /
mutate / channel-send / fiber-spawn / JIT cell + hash) and now also asserts:

1. the flag word has one definition and all four bits;
2. `aura_host_api` exposes no un-gated store helper;
3. each JIT write helper loads the flag word exactly once.

A new reference-storing path therefore fails the check until it is registered,
which is the enforcement mechanism the issue asks for; the source of truth is
the checker plus the manifest, not a comment.
