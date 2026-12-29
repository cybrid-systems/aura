# Test homes — where new cases go

**Agents: read this before creating a test.** This file is the one decision
tree and the genealogy. It covers Aura, Python, and C++.

`python3 build.py gate` rejects a newly added issue-numbered file. The
optional pre-commit hook runs the same check on staged adds. A missing
`core.hooksPath` does not skip the gate. Modifying or deleting a historical
numbered file is allowed.

Issue numbers belong in case metadata, comments, and coverage manifests —
not in a new filename.

**Manifest policy:** [`COVERAGE.md`](COVERAGE.md). Do not add a substring-only
`check_*.py`, and do not put an issue number in a new check filename.
**Hot-path matrix only:** [`STRATEGY.md`](STRATEGY.md).

## Fast loop

Local and agent default, before a full tier:

    python3 tests/run.py affected [paths…]
    ./build.py test affected [paths…]

Omit the paths and the command reads the workspace diff: merge-base with
`origin/main` (or `AURA_GIT_BASE`), the index, unstaged edits, and
untracked files. Each path is matched against this genealogy — the home
file, the touched paths below, and a Python theme's `PARTS` modules.
A hit runs that L1 file or that Python theme, then a small core
(`lib/std/test.aura` via one `std/test` case, and
`tests/fixtures/smoke.json`). It does not compile the issue-farm and
it does not run any other theme.

A changed `tests/suite/*.aura` runs that file. A C++ home is reported
and not compiled; the next step is `./build.py test pr`. An l2 process
theme stays on `python3 tests/run.py process --tier l2`.

Before merging to main, run the suite named on the home row for that
domain (or that domain's merge wave). CI still runs the full L1 suite
(`./build.py test suite` inside `./build.py test ci`) and the existing
issue-farm.

If the diff maps to no home, the command exits non-zero. It names the
paths and tells you to register one with `python3 tests/run.py home
"<query>"` or to run `./build.py test pr`. It does not exit zero after
running nothing. `--plan` prints the selection and does not run it.

## Aura behavior suites (L1)

Append one named case under `tests/suite/`. The only API to teach is
`std/test`: `(test-file …)`, `(test-case name meta body…)`, `(test-finish)`.
`meta` is `(hash)` or `(hash "issue" N "tags" (list "…"))`. A failure prints
`file:name (#issue) FAILED` and the process exits non-zero after the other
cases. Do not start a new per-file `*fails*` counter.

Ask before creating a file:

```
python3 tests/run.py home "<query>"
python3 tests/run.py cover --issue N
python3 tests/run.py cover --name <symbol>
```

`home` prints the one theme file, a `std/test` append snippet, and the rule
for a surface that has no home yet. A miss says it was not found and does
not guess a path. `cover` reads case metadata from the suites (file, case
name, issue). It does not compile the issue-farm and it is not a second
handwritten inventory.

## Aura L1 homes

Until a merge wave retargets a row, the home is the closest existing file.
Append there. Names `std/iter` re-exports are the `std/list` contract. Names
`std/algorithm` re-exports are the `std/sort` contract.

| Surface | Home now | Ask with |
|---|---|---|
| std/string | `tests/suite/string_join.aura` | `string-join`, `std/string` |
| std/list | `tests/suite/list_srfi.aura` | `iota`, `std/list`, `std/iter` |
| std/vector | `tests/suite/vector_srfi.aura` | `vector-ref`, `vector-map`, `std/vector` |
| std/sort | `tests/suite/sort_srfi.aura` | `sorted?`, `list-sort`, `std/sort`, `std/algorithm` |
| std/json | `tests/suite/json_reg_split.aura` | `json-parse`, `std/json` |
| std/world-state | `tests/suite/world_state_facts.aura` | `world-state`, `ws:value`, `ws:assert!`, `ws:snapshot` |
| std/reasoner | `tests/suite/reasoner_derive.aura` | `std/reasoner`, `reasoner:derive`, `reasoner:rule!`, `reasoner:incremental!` |
| std/temporal-guard | `tests/suite/temporal_guard_clock.aura` | `std/temporal-guard`, `tg:fresh-within?`, `tg:freshness`, `tg:watchdog` |
| std/spatial | `tests/suite/spatial_geometry.aura` | `std/spatial`, `sp:tf-lookup`, `sp:se3-compose`, `sp:inside?`, `tf-tree` |
| std/behavior-tree | `tests/suite/behavior_tree_tick.aura` | `std/behavior-tree`, `bt:tick`, `bt:sequence`, `bt:selector`, `bt:action` |
| std/action-contract | `tests/suite/action_contract_gate.aura` | `std/action-contract`, `ac:gate-action`, `ac:execute`, `ac:learn!`, `ac:define!` |
| std/evo | `tests/suite/evo_trace_default.aura` | `evo:trace`, `evo:records`, worldline |
| std/extract and std/agent extractors | `tests/suite/export_contracts.aura` | `extract-code`, `llm:extract-code` |
| std/refactor and std/safe-refactor | `tests/suite/refactor_rename_inline.aura` | `refactor:rename-var`, `refactor:inline-function`, `safe-refactor:replace-fn` |
| std/contract (invariants + protection sets) | `tests/suite/contracts_invariants.aura` | `contract:set`, `contract:protect`, `contract:invariant`, `std/contract` |
| std/contract (engine hard gate) | `tests/suite/contract_hard_gate.aura` | `contract-protected`, `protected-no-operator`, direct `mutate:*`, hard gate |
| std/gate (unified acceptance gate) | `tests/suite/gate_unified.aura` | `gate:new`, `gate:evaluate`, `gate:install!`, `gate:keep?`, `std/gate` |
| std/validation (splits + multiple-testing haircut) | `tests/suite/validate_split.aura` | `val:split`, `val:deflate`, `val:evidence`, `std/validation`, purge, embargo |
| std/mutate (mutate:* operator catalog) | `tests/suite/mutate_catalog.aura` | `mutate:catalog`, `mutate:catalog-entry`, `mutate:catalog-check`, `std/mutate` |
| std/contract (negative selection / anomaly detectors) | `tests/suite/contracts_negative_selection.aura` | `negative:train`, `negative:detect`, `negative:register`, `std/negative` |
| std/feedback (one transform's record) | `tests/suite/feedback_record.aura` | `feedback:rebind`, `feedback:transform`, `ws:diff`, `mutation:trace`, `std/feedback`, `std/source-diff` |
| std/search | `tests/suite/search_clonal.aura` | `search:init`, `std/search` |
| std/edit-search | `tests/suite/edit_search.aura` | `std/edit-search`, `edit-search:run`, `stage gate` |
| std/race | `tests/suite/fiber_race.aura` | `std/race`, `race:halving`, `fiber race` |
| std/schedule | `tests/suite/schedule.aura` | `std/schedule`, `schedule:after`, `timer` |
| std/webhook | `tests/suite/webhook.aura` | `std/webhook`, `webhook:route!`, `webhook` |
| std/websocket | `tests/suite/websocket.aura` | `std/websocket`, `ws:broadcast!`, `websocket` |
| std/portfolio | `tests/suite/portfolio_select.aura` | `std/portfolio`, `portfolio:run` |
| lang/module | `tests/suite/module.aura` | `lang/module`, `overwrite warning` |
| lang/parser | `tests/suite/paren_semi_comment.aura` | `unclosed list`, `(;` |
| runtime/fiber | `tests/suite/fiber_cancel_text.aura` | `fiber cancel`, `fiber:sleep` |
| runtime/orch | `tests/suite/orchestrator.aura` | `runtime/orch`, `orchestrator` |
| runtime/workspace | `tests/suite/workspace_source_ssot.aura` | `runtime/workspace`, `workspace` |
| typecheck oracle | `tests/suite/typecheck_three_paths.aura` | `typecheck-status`, `typecheck-current`, `--typecheck` |
| query / query: semantic view | `tests/suite/query_semantic_view.aura` | `query:defines`, `query:define-records`, `query:reaches`, `query:help`, `define-lookup` |
| regex | `tests/suite/regex_codepoints.aura` | `regex-find`, `regex-match?`, `regex-replace`, `regex-split`, `std/regex` |

Touched paths are the fast-loop map. A trailing slash is a directory.
A stem (no `.` in the last component) matches the end, `/`, `.`, or `_`.

- std/string: `lib/std/string.aura`
- std/list: `lib/std/list.aura`, `lib/std/iter.aura`
- std/vector: `lib/std/vector.aura`
- std/sort: `lib/std/sort.aura`, `lib/std/algorithm.aura`
- std/json: `lib/std/json.aura`, `src/compiler/evaluator_primitives_json.cpp`
- std/world-state: `lib/std/world-state.aura`, `lib/std/world-state.aura-type`, `tests/suite/world_state_facts.aura`
- std/reasoner: `lib/std/reasoner.aura`, `lib/std/reasoner.aura-type`, `tests/suite/reasoner_derive.aura`
- std/temporal-guard: `lib/std/temporal-guard.aura`, `lib/std/temporal-guard.aura-type`, `tests/suite/temporal_guard_clock.aura`
- std/spatial: `lib/std/spatial.aura`, `lib/std/spatial.aura-type`, `tests/suite/spatial_geometry.aura`
- std/behavior-tree: `lib/std/behavior-tree.aura`, `lib/std/behavior-tree.aura-type`, `tests/suite/behavior_tree_tick.aura`
- std/action-contract: `lib/std/action-contract.aura`, `lib/std/action-contract.aura-type`, `tests/suite/action_contract_gate.aura`
- std/evo: `lib/std/evo.aura`, `lib/std/evo-core.aura`, `src/compiler/evo_log.hh`, `src/compiler/evaluator_primitives_mutate`
- std/extract: `lib/std/extract.aura`
- std/contract: `lib/std/contract.aura`
- std/gate: `lib/std/gate.aura`, `lib/std/evo-core.aura`, `lib/std/contract.aura`, `lib/std/agent.aura`, `lib/std/safe-refactor.aura`, `lib/std/hot-strategy.aura`, `lib/std/rule.aura`
- std/validation: `lib/std/validation.aura`, `lib/std/gate.aura`, `lib/contrib/aura-evo-algos/hyper-heuristic.aura`
- std/negative: `lib/contrib/aura-evo-algos/negative.aura`, `lib/contrib/aura-evo-algos/qd.aura`, `lib/std/contract.aura`
- std/feedback: `lib/std/feedback.aura`, `lib/std/source-diff.aura`, `lib/std/workspace.aura`, `lib/std/ast.aura`, `tools/ast-viz.aura`
- std/search: `lib/std/search.aura`
- std/edit-search: `lib/std/edit-search.aura`
- std/race: `lib/std/race.aura`
- std/schedule: `lib/std/schedule.aura`
- std/webhook: `lib/std/webhook.aura`
- std/websocket: `lib/std/websocket.aura`
- std/portfolio: `lib/contrib/aura-evo-algos/portfolio.aura`
- lang/module: `src/compiler/evaluator_module_loader.cpp`, `src/compiler/evaluator_primitives_module.cpp`, `src/core/module_boundary.ixx`
- lang/parser: `src/parser/`, `src/compiler/diag.ixx`, `src/compiler/evaluator_primitives_diagnostic.cpp`
- runtime/fiber: `src/serve/fiber`, `src/serve/scheduler.cpp`, `src/serve/scheduler.h`, `src/core/fiber_context`, `src/compiler/fiber`, `src/compiler/evaluator_fiber`, `src/compiler/evaluator_primitives_fiber`, `src/compiler/evaluator_primitives_messaging.cpp`
- runtime/orch: `src/orch/`, `lib/std/orch.aura`
- runtime/workspace: `src/core/workspace`, `src/compiler/evaluator_workspace`, `src/compiler/evaluator_primitives_workspace`, `src/compiler/evaluator_primitives_query_workspace`, `lib/std/query-workspace.aura`
- typecheck oracle: `src/compiler/evaluator_primitives_eval.cpp`, `src/compiler/evaluator_typecheck.cpp`, `src/compiler/service_typecheck.cpp`, `src/compiler/reg_split_parts_decl.inc`
- query / query: semantic view: `src/compiler/evaluator_primitives_query`, `src/compiler/evaluator_defuse_index.cpp`, `lib/std/query.aura`
- regex: `src/compiler/evaluator_primitives_math.cpp`, `src/compiler/regex_utf8.hh`, `lib/std/regex.aura`

Core, when a home is selected or one of these files changes:
`lib/std/test.aura`,
`tests/fixtures/smoke.json`, `tests/python/smoke_cases.py`.

These files may still use an older harness. New cases use `std/test`.
An unclosed program cannot sit inside `test-case`; put it in its own
`tests/suite/<module>_<feature>.aura` with `;; expect-err:`.

## Python process homes

These compare processes, faces, and grants. Behavior assertions do not go here.

| Surface | Home now | Ask with |
|---|---|---|
| CLI / help | `tests/python/process/test_cli_help.py` | `--help` |
| Diagnostic location (`--load` vs file face vs oneshot) | `tests/python/process/test_diagnostic_location.py` | `--load`, `oneshot` |
| cross-mode | `tests/python/process/test_cross_mode.py` | `cross-mode` |
| sandbox / Restricted | `tests/python/process/test_sandbox.py` | `Restricted`, `AURA_SANDBOX` |
| package manifest (`aura.toml`) | `tests/python/process/test_package_manifest.py` | `aura.toml`, `package manifest` |
| package lock (`aura.lock`) | `tests/python/process/test_package_lock.py` | `aura.lock`, `minimal version selection` |
| package cache (`aura vendor`) | `tests/python/process/test_package_fetch.py` | `package cache`, `aura vendor` |
| package index (`aura publish`) | `tests/python/process/test_package_index.py` | `package index`, `aura publish` |
| package native (`aura pkg`) | `tests/python/process/test_package_native.py` | `package native`, `aura pkg` |
| package templates (`aura new package`) | `tests/python/process/test_pkg_templates.py` | `package templates`, `aura new package` |
| package commands (`aura add`) | `tests/python/process/test_pkg_commands.py` | `package commands`, `aura add` |
| package capability (`aura pkg audit`) | `tests/python/process/test_package_caps.py` | `package capability`, `pkg audit` |
| aura ext (`ext load`) | `tests/python/process/test_aura_ext.py` | `aura ext`, `ext load` |
| embodied commonsense pilot | `tests/python/process/test_embodied_commonsense_pilot.py` | `embodied-commonsense`, `embodied pilot`, `pilot report` |

Package manifest roots: `src/cli/package_manifest.cpp`, `src/cli/package_manifest.hh`.

Package lock roots: `src/cli/package_lock.cpp`, `src/cli/package_lock.hh`.

Package cache roots: `src/compiler/package_roots.cpp`, `src/compiler/package_roots.hh`, `src/compiler/package_tree.hh`, `src/compiler/module_search.hh`.

Package index roots: `src/cli/package_index.cpp`, `src/cli/package_index.hh`, `tools/pkg/check_index.py`, `docs/pkg/index.md`.

Package native roots: `src/compiler/package_native.cpp`, `src/compiler/package_native.hh`, `src/compiler/ed25519_verify.cpp`, `src/compiler/ed25519_verify.hh`, `docs/pkg/native.md`.

Package capability roots: `src/compiler/package_caps.cpp`, `src/compiler/package_caps.hh`, `docs/pkg/capabilities.md`.

Aura ext roots: `include/aura_ext.h`, `lib/rt/ext.c`, `docs/abi/aura-ext.md`.

Embodied commonsense pilot roots: `examples/embodied-commonsense/pilot.aura`, `tests/python/process/test_embodied_commonsense_pilot.py`, `docs/rfc-v0.3.17-embodied-commonsense-stdlib.md`, `docs/stdlib/embodied-commonsense.md`.

A change to the home file, or to a module named in its `PARTS` tuple,
selects that theme. The fast loop runs the theme file. It does not run
the other process themes.

## C++ query homes

The theme batch table below stays the C++ map. `home` prints one file for
the words in this table. Schema-only rows still go in
`tests/compiler/obs_schema_cases.hpp`. The fast loop matches the home
file and does not compile it. Other C++ sources are unmapped until a
row above gains a touched path; the command then exits non-zero and
points at `./build.py test pr`.

| Theme | Home now | Ask with |
|---|---|---|
| Arena | `tests/core/test_arena_batch.cpp` | `arena` |
| FlatAST | `tests/core/test_flatast_atomic_lock_batch.cpp` | `FlatAST` |
| Mutation boundary | `tests/compiler/test_mutation_boundary_batch.cpp` | `mutation boundary` |
| Occurrence | `tests/compiler/test_mutation_occurrence_dirty_batch.cpp` | `occurrence` |
| Linear ownership | `tests/compiler/test_linear_cross_closure.cpp` | `linear` |
| Dead coercion | `tests/compiler/test_dead_coercion_batch.cpp` | `dead coercion` |
| AOT / SpecJIT | `tests/compiler/test_jit_aot_hot_update_unit_batch.cpp` | `SpecJIT` |
| Observability schema | `tests/compiler/obs_schema_cases.hpp` | `obs schema` |
| Capability / sandbox | `tests/core/test_capability_sandbox_batch.cpp` | `capability` |
| Hot-path | `tests/core/test_hotpath_matrix_batch.cpp` | `hotpath` |

## Not a home

`lib/std/tests/` is not a home. Move a valid case into the suites above.
Do not create `test_issue_N.py`, `*_N.aura`, or `test_*_NNNN.cpp`.

## Decision tree

Local / agent default is the fast loop (`python3 tests/run.py affected`).
Before merging, run the suite named on the home row for that domain.
CI runs the full L1 suite and the existing issue-farm
(`./build.py test ci`).

```
1. Ask. Do not guess a file.

     python3 tests/run.py home "<query>"
     python3 tests/run.py cover --issue N
     python3 tests/run.py cover --name <symbol>

   A hit prints `home: <path>` and an append snippet. A miss starts with
   `not found:` and does not name an existing file. A tie lists both
   paths and says not to guess.

2. Append in the language that hit prints.

   Aura
     Append one (test-case ...) to that file. Keep a single (test-file ...)
     and a single (test-finish). If the file still uses an older harness,
     still append the std/test shape. Do not add another failure counter.
     An unclosed program cannot sit inside test-case. Give it its own
     tests/suite/<module>_<feature>.aura with ;; expect-status: and
     ;; expect-err:.

   Python
     Process checks (CLI / help, diagnostic location, cross-mode,
     sandbox / Restricted) append a unittest method on that home.
     Behavior assertions do not go in those files.

   C++
     Add an AC function and call it from main / run_all.
     Schema-only rows (query:*-stats / engine:* key) go in
     tests/compiler/obs_schema_cases.hpp
     (+ production_sweep_cases.hpp when the production flag is set).
     Stop. No new .cpp for a schema row.

3. No home yet? Create one theme file. No issue digits in the name.

   Aura:  tests/suite/<module>_<feature>.aura
   C++:   tests/<src-module>/test_<module>_<feature>.cpp
          register once:
            aura_add_domain_test(test_<module>_<feature>)
            aura_domain_test_link_light(...)
            add_dependencies(all_domain_test_targets ...)
   Python behavior does not get a new test_issue_*.py.
   The issue number goes in the case metadata, a comment, or
   scripts/coverage/manifests/<N>.json.

4. Never create these (the gate fails the add; editing an existing
   file is allowed):

   - tests/**/test_issue_*.py
   - tests/**/test_*_<3–5 digits>.py
   - tests/suite/*_<3–5 digits>.aura
   - tests/suite/issue_<3–5 digits>_*.aura
   - tests/suite/issue_<3–5 digits>.aura
   - scripts/coverage/checks/check_*_<3–5 digits>*.py
   - scripts/coverage/checks/check_<3–5 digits>_*.py
   - scripts/coverage/checks/check_<3–5 digits>.py
   - tests/issues/test_issue_N.cpp
   - tests/**/test_issue_*.cpp
   - tests/**/test_*_<3–5 digits>.cpp
   - new tests/test_*.cpp at the repo root

   lib/std/tests/ is not a home. A new check script, when one is truly
   required, has no issue digits. This refusal does not ask for a new
   check script.
```

## Preferred homes (theme → file)

| Theme / keywords | Prefer this home | Dir |
|------------------|------------------|-----|
| Arena / compact / Moving densify / pin hooks | `test_arena_batch.cpp`, `test_gc_compact_batch.cpp`, pin suites | `core/` |
| FlatAST locks / atomics / SoA columns | `test_flatast_atomic_lock_batch.cpp`, `test_soa_batch.cpp` | `core/` / `compiler/` |
| Mutation boundary / guard / hold | `test_mutation_boundary_batch.cpp`, `test_mutation_guard_unit_batch.cpp` | `compiler/` |
| Occurrence / dirty-key / cone / TypeVar refined | `test_mutation_occurrence_dirty_batch.cpp` or existing occurrence suite | `compiler/` |
| Linear ownership / cross-closure escape | **`test_linear_cross_closure.cpp`**, `test_linear_ownership_batch.cpp` | `compiler/` |
| Dead coercion / CastOp density | `test_dead_coercion_batch.cpp`, castop suites | `compiler/` |
| AOT / SpecJIT / relower / stamp | `test_jit_aot_hot_update_unit_batch.cpp`, `test_incremental_relower_batch.cpp` | `compiler/` |
| Observability schema / metrics keys | `obs_schema_cases.hpp` + `test_obs_schema_matrix.cpp` | `compiler/` |
| Capability / sandbox / grant / Restricted | `test_capability_sandbox_batch.cpp`, security suites | `core/` / `compiler/` |
| Fiber / steal / reclaim / safepoint | fiber resume batch / serve suites | `serve/` / `compiler/` |
| Mailbox BP / hold / drain | existing mailbox suites | `serve/` / `orch/` |
| Orch / agent / parallel-intend | orch suites under `tests/orch/` | `orch/` |
| Hot-path matrix / multi-axis chaos | `test_hotpath_matrix_batch.cpp` | `core/` |

If unsure: `rg -n 'keyword' tests/compiler tests/core tests/serve tests/orch` and **extend the closest thematic file**.

## Consolidation waves (existing issue-suffixed files)

**Historical scan (not the how-to):** [`CONSOLIDATION_PLAN.md`](CONSOLIDATION_PLAN.md).


**Status (2026-08-04):** multi-TU thematic batches done. Historical files keep
`_*NNNN` names as **member TUs** (`run_test_*` + `AURA_ISSUE_BATCH_MEMBER`);
**standalone `aura_add_domain_test` for issue-suffixed targets is removed**
(exception: special `test_nodeview_roundtrip` reflect dual-TU). CI / `all_domain_test_targets`
runs the batch drivers below.

| Wave | Family | Batch home | Status |
|------|--------|------------|--------|
| W0 | linear cross-closure #2563/#2612/#2623 | `compiler/test_linear_cross_closure.cpp` (single-TU fold) | done |
| W1 | FlatAST / column locks atomics | `core/test_flatast_atomic_lock_batch` | done |
| W2 | security / capability / grant / Restricted | `compiler/test_security_capability_batch` | done |
| W3 | densify / pin / Moving / envframe | `core/test_densify_pin_batch` | done |
| W4 | AOT / SpecJIT / stamp / relower | `compiler/test_aot_jit_stamp_batch` | done |
| W5 | mailbox / fiber / residual / chaos | `serve/test_mailbox_fiber_batch` | done |
| W6 | occurrence / cone / coercion | `compiler/test_occurrence_coercion_batch` | done |
| W7 | linear ownership residual | `compiler/test_linear_misc_batch` | done |
| W_orch | orch / agent | `orch/test_orch_agent_batch` | done |
| W_obs | obs / health leftovers | `compiler/test_obs_misc_batch` | done |
| W_other | leftovers | `compiler/test_misc_issue_fold_batch` | done |

**Tool:** `python3 scripts/tools/fold_issue_test_wave.py --wave W1 --apply`

**Next (optional):** strip `_NNNN` from member filenames when unique + rewrite
manifests (naming hygiene only — binary sprawl already fixed).

After further folds: regen `test-registry.json` + inventory.

## Enforcement

- **gate (hard):** `python3 build.py gate`, including `--changed` and the CI
  gate job, runs `scripts/tools/check_new_test_files.py`. It fails paths
  added versus `origin/main`, staged adds, and untracked files. It does not
  read `core.hooksPath`.
- **pre-commit:** the same script, staged adds only (`--cached`).
- A modified or deleted historical numbered file passes. A rename that shows
  up as delete + add fails when the new name is still on the never-create list.
- **Scaffold:** `tests/scaffolds/module_test_scaffold.cpp` — no issue suffix in the name.
- **Policy authority:** this file. Other docs point here.
