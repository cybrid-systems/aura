# Contributing (Aura)

Entry points for humans and AI Agents working in this repository.

## Testing

- How to add a test: [tests/HOMES.md](../tests/HOMES.md) (`python3 tests/run.py home "<query>"`). Do not add a new issue-numbered test file. `python3 build.py gate` rejects the add.
- Hot-path matrix only: [tests/STRATEGY.md](../tests/STRATEGY.md)
- Manifest policy (no issue digits in a new `check_*.py`): [tests/COVERAGE.md](../tests/COVERAGE.md)
- How to run suites: [tests/README.md](../tests/README.md)
- REPL pty/pipe checklist (v0.3.19): `python3 tests/python/repl_pty_checklist.py`
  (`--strict` for W4 acceptance); see [rfc-v0.3.19-repl.md](rfc-v0.3.19-repl.md)

## Gate and arm64 verification

- `python3 build.py gate` runs the scheduler/offload tests under three stdin
  shapes when a build tree exists, and triggers `ci-smoke` when the diff
  touches `src/serve/`, `src/offload/`, `src/compiler/evaluator_gc*`,
  `src/compiler/evaluator_eval_flat*`, or `src/compiler/aura_jit_runtime*`.
- `python3 build.py ci-smoke` — incremental `RelWithDebInfo` (`build-ci-smoke`)
  smoke: park handoff × 3 stdin × 10 rounds, `test_ext_offload.py`,
  `gc_blocked_wait.py` under CPU contention, and `swarm.aura` × 5.
- `python3 build.py ci-stress` — pre-release high-intensity run (park × 3 × 100,
  `swarm.aura` × 100, `gc_blocked_wait.py` × 10) with background CPU contention.
- `python3 scripts/ci/verify_arm64_angel.py` — syncs the current diff as a
  patch to `angel:~/code/aura` and runs `build.py verify-arm64` there. A dirty
  remote tree gets a temporary worktree; it never stashes or resets, and never
  modifies a dirty main workspace. Do not drive angel and the VM at once.

## C++ style

- Rules and gate markers: [cpp-style.md](cpp-style.md) (Issue #4936)
- Changed-lines clang-tidy gate: `scripts/clang_tidy_changed_lines.py`

## Engine primitives (C++)

Adding or changing built-in primitives follows the **primitive authoring contract**:

- Contract: [stdlib/primitive-authoring-contract.md](stdlib/primitive-authoring-contract.md) (Issue #2915)
- Tiers + registration gate: [stdlib/primitive-tiers.json](stdlib/primitive-tiers.json) (kernel / stdlib-candidate / delete, Issue #5008)
- Error-return convention: [stdlib/primitive-error-convention.md](stdlib/primitive-error-convention.md) (Issue #2914)
- Scaffold header: `src/compiler/prim_registrar_scaffold.hh` (`register_prim` + `PrimSpec`)
- Central registration map: `src/compiler/evaluator_primitives_registry.cpp` (#1552)
- Generated catalogs: [generated/primitives.md](generated/primitives.md), [generated/primitives-registry.md](generated/primitives-registry.md)

**Do not invent new registration styles.** Prefer `register_prim`. `register_render_hot_prim` is retired with the tui:* surface (#2626).

## Multi-fiber heap quotas (Agent self-evo)

Soft limits on `pairs` / `strings` / `vectors` growth for concurrent Agent loops:

- Contract: [stdlib/prim-heap-quota.md](stdlib/prim-heap-quota.md) (Issue #2916)
- `(resource:quota-set "pairs"|"strings"|"vectors" N)` + `(engine:metrics "query:prim-heap-quota-stats")`

## Agent recovery closed loop

Error → diagnose → safe fix under Guard → clear hold → poll stats:

- Contract: [stdlib/agent-recovery.md](stdlib/agent-recovery.md) (Issue #2917)
- `(agent:recover-from-error err code)` + `(engine:metrics "query:agent-recovery-stats")`

## Workspace source SSOT

FlatAST is authoritative after mutate; do not trust cached set-code text:

- Contract: [stdlib/workspace-source-ssot.md](stdlib/workspace-source-ssot.md) (Issue #2920)
- Prefer `(current-source :workspace)` / live unparse for JIT & serialize

## current-source roundtrip tests

Parse → unparse → re-parse matrix for agent source loops:

- [stdlib/current-source-roundtrip.md](stdlib/current-source-roundtrip.md) (Issue #2921)
- [stdlib/ast-unparse.md](stdlib/ast-unparse.md) (Issue #2922)
- Extend `kRoundtripNoMutate[]` in `tests/compiler/test_current_source_roundtrip.cpp`

## Docs regeneration

```bash
./build.py docs
```
