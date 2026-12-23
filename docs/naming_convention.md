# Aura naming convention

This document is the authoritative naming policy for Aura. It is enforced by
`scripts/coverage/checks/check_naming_convention.py` and the clean-code gates
added in v0.3.14 (#6143 / #6156). Issue numbers are provenance metadata, not
part of any public name.

## 1. General principles

- Names describe the behaviour, data or invariant. They never encode an issue
  number, PR number, batch number or date.
- Do not put a 3–4 digit issue number into a file name, directory name,
  identifier, CTest name, CMake function name or Python `def test_*` name.
  See `tests/HOMES.md` for where new tests belong.
- Provenance belongs in comments, commit messages, coverage-manifest metadata
  or Aura case metadata: `(hash "issue" N)` is the canonical suite form.
- Prefer established project vocabulary (`evaluator`, `service`, `receiver`,
  `mailbox`, `tenant`, `safepoint`) over invented abbreviations.
- Keep a name stable once it is part of a public boundary; rename with a
  dedicated refactor commit and update all callers.
- A small whitelist of numeric names that are genuinely standard, protocol or
  bit-width names (for example `fe_reduce_256`, `steal_score_bucket_100_149`)
  is recorded with a reason in `scripts/tools/check_issue_numbered_identifiers.py`.
  There is no catch-all exemption.

## 2. Modules & files

- Module interface files use `.ixx`; never introduce `.cppm`.
- Production headers use `.hh`; C ABI / third-party headers that must keep
  `.h` are documented in `docs/cpp-style.md`.
- Source and test file names use lower_snake_case describing the domain and
  scenario, e.g. `tests/suite/string_join.aura`,
  `tests/compiler/test_mutation_boundary_batch.cpp`,
  `scripts/coverage/checks/check_test_binding.py`.
- Directories are domain names, never an issue identifier (`issue_5373/` is
  forbidden for new trees).
- CTest names, CMake targets and functions follow the same rule as file names.
- Python test modules may use `test_<domain>.py`; non-`test_` helper modules
  use `<domain>_<role>.py`.

## 3. Types, values, functions

- Types: `PascalCase` (`Evaluator`, `PublishedSnapshot`). Strong ids are
  dedicated types (`NodeId`, `SymId`, `SlotIndex`), not bare integers with
  ambiguous meaning.
- Functions: lower_snake_case, verb-led where useful (`register_*`,
  `reclaim_*`, `publish_*`). Predicates end with `?` only in Aura; C++ uses
  `is_` / `has_` / `can_`.
- Values and constants: `constexpr` with descriptive names; global constants
  use `kPascalCase` in C++ and `UPPER_SNAKE_CASE` only for macros. Byte counts,
  page counts, widths and durations use typed wrappers or `std::chrono`
  literals instead of bare integers.
- C++26 abstractions: constrain templates with concepts, express ranges with
  `pre` / `post` / `contract_assert`, and use `AURA_HOT_CONTRACT` /
  `AURA_HOT_CHECK` on hot paths. Any contract predicate is side-effect free.
- Aura definitions use lower-kebab-case, e.g. `wh-sort-routes`. Standard
  library exports keep their documented surface names.

## 4. Primitive & metrics naming

- Primitives use `namespace:verb-noun` naming, with `:` separating the
  domain and operation (`query:reaches`, `fiber:sleep`).
- Metrics and snapshot keys use lower-kebab-case and describe the measured
  quantity (`gc-marked-bytes`, `fiber-parked-count`), never a schema or issue
  number. Legacy numbered keys are dual-written only during the deprecation
  window documented in `docs/legacy-key-migration.md`.
- Schema and observability keys are stable structured identifiers. Register
  runtime-configurable entries in `src/core/runtime_config_table.inc`.
- PrimMeta blocks accompany primitive metadata: `Purpose:`, `Pre:`, `Post:`,
  `Safety Class:` and `AI-Native Rationale:` fields are required where the
  primitive template applies.

## 5. Comment templates

Use concise comments that explain why, invariants and failure modes. For
primitive and boundary declarations use the canonical template:

```cpp
// Purpose: <what the boundary does>
// Pre: <precondition or contracts>
// Post: <postcondition or contracts>
// Safety Class: <pure | runtime | effectful>
// AI-Native Rationale: <why an agent can reason about / change it safely>
```

For Aura suite cases, trace the source issue in metadata:

```lisp
(test-case "scenario-name" (hash "issue" 1234 "tags" (list "domain"))
  ...)
```

## 6. AI-Native rationale standards

- Explain the invariant, not the history: an agent reading the file must know
  what must remain true and which observable proves it.
- Point to the contract (`pre`, `post`, `contract_assert`, `static_assert`) or
  the test that enforces the invariant.
- Do not cite issue numbers in new identifiers or filenames; cite them only as
  provenance in comments or metadata.
- Keep rationale short (one or two sentences) and update it when the contract
  changes. Stale rationale is a defect.
