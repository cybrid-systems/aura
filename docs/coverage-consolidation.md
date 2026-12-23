# Coverage scripts and manifests consolidation (v0.3.14 #6148)

Coverage checks are grouped by domain instead of one `check_*.py` per issue.

| Before | After |
|---|---|
| `1061` `check_*.py` scripts (one per historical contract) | `9` domain aggregates `scripts/coverage/checks/check_domain_*.py` + `1061` logic modules under `scripts/coverage/modules/` (and `scripts/coverage_*.py` for frozen root checks) |
| `579` numeric manifests (`manifests/<issue>.json`) | `7` domain manifests (`manifests/<domain>.json`) with structured `entries[].issue` provenance |
| `824` `"Issue #..."` contains-pin needles in manifests | `0` (removed; 52 citation-only rows keep structural `exists`/`nonempty` checks) |
| `manifest_skip.txt`, `simple_check_grandfather.txt`, `build_wiring_legacy.txt` freeze lists | removed/emptied; skip state lives in structured manifest entries |

Mapping (old script → module + domain aggregate; old manifest → domain file):
`scripts/coverage/consolidation_map.json`.

Every old check is still executed with its original argv (`scripts/coverage/module_registry.json`),
now via `subprocess` inside its domain aggregate; exit codes propagate, so coverage and
strictness are unchanged. Full details of each check's behavior remain in the moved module.
