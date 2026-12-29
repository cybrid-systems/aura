# Standard library layering (#5693)

This is the boundary between std (ships with the aura binary; the version
follows Aura) and a third-party package (its own repository, its own semver).
Epic #5691 stays open. This page classifies `lib/std`. It does not move
modules, and it does not add a package manager.

The table is the live `lib/std/*.aura` set: **104** modules
(留 100, 下沉 4). #5710 removed the six 删除 and 移出 modules, #5707
moved the 14 `aura-evo-algos` modules to `lib/contrib/aura-evo-algos/`, and
#5708 moved the 5 `aura-kir` modules to `lib/contrib/aura-kir/`, and #5709
moved `mcp` to `lib/contrib/aura-mcp/` and `git` to `lib/contrib/aura-git/`
(a native libgit2 backend; aura keeps the `git-jail` policy prim); they are
listed under [Retired](#retired-5710).
The epic's "123 modules" was main `88886c2a`. A sibling `.aura-type` file is
a companion, not a module. `lib/std/tests/` is not a std module.

## Criteria

A module leaves std when any of these hold:

1. It binds a specific product protocol or format (PG, Kafka, Redis, ONNX, MCP, the git CLI). It becomes a package.
2. It depends on an external library or an external program. It becomes a package.
3. Its release cadence follows upstream, not Aura. It becomes a package.
4. It is a domain algorithm family or a code-generation backend, not language or runtime infrastructure. It becomes a package.
5. It is a compatibility shim, a one-shot tool, or a benchmark script. Delete it, or move it to `tools/` or `tests/`.

A facility that needs the scheduler, the GC, a security hook, or a hot path
becomes a core primitive. std keeps a thin wrapper.

| Decision | Meaning |
|----------|---------|
| 留 | Stays in std. |
| 迁出 | Leaves for a package. `require` prints one process-wide stderr warning that names the package. The implementation stays until the remediation issue. |
| 下沉 | The hot path or the base type becomes a core primitive. The std module stays as a wrapper. No package warning. |
| 删除 | Not a library. The remediation issue removes it. No package warning. |
| 移出 | Moves to `tools/` or `tests/`. No package warning. |

## Require graph, measured on this tree

- `evo`, `evo-core`, `evo-meta`, `gate`, `search`, `proposer`, and `feedback` do not require any of the 14 `aura-evo-algos` modules.
- No std module outside those 14 requires one of them. The bench runner that required `std/ant` moved to `tests/bench/bench.aura` (#5710).
- `orch` does not require `boids`. `swarm` does. `boids` still leaves: criterion 4, and #5707 names it.
- `kir-build` requires `cbuild`. `cbuild` does not require `kir`. `cbuild` stays (#5180, #5708); `aura-kir` declares `exec`, `read`, and `write` because std code is judged by its nearest non-std caller.
- `llm` requires `secret`. `secret` is the credential store (#5417), not a hash or signature primitive, so it stays.
- `std/synthesize` holds the test-driven loop (formerly `synthesize-v2`), the template listing, and `synthesize:pipeline` (formerly `pipeline`, which served only synthesize) (#5710).

## Modules the preliminary list did not name

Classified here by the criteria above:

| Module | Decision | Why |
|--------|----------|-----|
| adaptive | 留 | Agent API discovery and diagnostics. No product protocol, no external program. |
| algorithm | 留 | List algorithms on `std/list` and `std/sort`. |
| combinators | 留 | `compose`, `curry`, and `identity`. |
| csub | 留 | Interpreter semantics of the C subset (#5574), so `aura` and `--emit-c` agree. With `ffi` and `cbuild`. |
| data | 留 | Trie on `std/hash`. |
| text | 留 | Thin wrapper over the host `ac:*` primitives (#5723), plus a pure reference. Same class as `regex`. |
| core | 留 | Deprecated facade after #5003. Still language infrastructure. #5710 does not name it. |

## Not a current module

- Crypto and CSPRNG sink to core; `std/crypto` is the thin wrapper (#5701). `std/random` stays the deterministic PRNG and is not a CSPRNG. The check fails closed on an unregistered `*.aura`.
- `bench-tasks.json` is data, not a module. It moved with the bench runner to `tests/bench/` (#5710).

## Warning

The first successful load of a 迁出 module in a process prints one stderr line:

```
warning: std/<module> is leaving the standard library for the <package> package (#<issue>)
```

A second `require` in the same process does not print it again. The list is
`kStdLeaving` in `src/compiler/std_retired.hh`. The layering
check fails when that array and the 迁出 rows disagree. The line is not an
internal error. It is not written with `(display ...)`, which would land on
stdout. Delete, move-to-tools, and core-sink modules do not warn.
`AURA_STD_LEAVING=deny` or `--deny-std-leaving` makes this warning, and the
merged-into-std warning, an error.

## Table

Line counts are physical lines of `lib/std/<module>.aura` on the tree that
added this page. They are a snapshot. The check compares module names,
decisions, destinations, and issue links. It does not compare the counts.

| module | lines | decision | reason | destination | issue |
|--------|------:|----------|--------|-------------|-------|
| `INDEX` | 368 | 留 | The stdlib catalog. | std | — |
| `action-contract` | 674 | 留 | Embodied common-sense stdlib: PDDL-style contracts, safety gateway, replay-gated learning over std/evo-lifecycle. Pure Aura with .aura-type. | std | — |
| `adaptive` | 211 | 留 | Agent API discovery and diagnostics. No product protocol and no external program. | std | — |
| `agent` | 871 | 留 | Agent or LLM loop. Stays with Aura; it does not bind one vendor protocol. | std | — |
| `algorithm` | 89 | 留 | List algorithms on std/list and std/sort. Language utility. | std | — |
| `ast` | 108 | 留 | Workspace, query, or engine discovery. Language and agent infrastructure. | std | — |
| `atomic-swap` | 158 | 留 | Change and hot-update runtime. It sits on the mutation boundary, so it stays with Aura. | std | — |
| `behavior-tree` | 779 | 留 | Embodied common-sense stdlib: behavior trees, scoped blackboard, non-blocking fiber ticks, JSON/Mermaid export. Pure Aura with .aura-type. | std | — |
| `bitwise` | 71 | 留 | R7RS or SRFI baseline. Language infrastructure, same release as Aura. | std | — |
| `bus` | 483 | 留 | Agent or LLM loop. Stays with Aura; it does not bind one vendor protocol. | std | — |
| `bus_agent_cli` | 256 | 留 | Agent or LLM loop. Stays with Aura; it does not bind one vendor protocol. | std | — |
| `capability` | 11 | 留 | Workspace, query, or engine discovery. Language and agent infrastructure. | std | — |
| `case-lambda` | 54 | 留 | R7RS or SRFI baseline. Language infrastructure, same release as Aura. | std | — |
| `cbuild` | 239 | 留 | Content-addressed build cache. native-trial (#5180) depends on it. #5708 keeps it in std. | std | — |
| `char` | 65 | 留 | R7RS or SRFI baseline. Language infrastructure, same release as Aura. | std | — |
| `combinators` | 43 | 留 | compose, curry, and identity. Language utility. | std | — |
| `contract` | 707 | 留 | Evolution runtime: candidates, gates, proposals, or the search protocol. Not an algorithm family. | std | — |
| `core` | 122 | 留 | Deprecated facade after #5003 (duplicates of list and iter). Still language infrastructure. #5710 does not remove it. | std | — |
| `csub` | 261 | 留 | Interpreter semantics of the C subset (#5574), so aura and --emit-c agree. Language infrastructure, with ffi and cbuild. | std | — |
| `csv` | 61 | 留 | Data or IO surface. No specific product protocol and no external program. | std | — |
| `data` | 49 | 留 | Trie on std/hash. Language data structure. | std | — |
| `datetime` | 203 | 留 | Data or IO surface. No specific product protocol and no external program. | std | — |
| `diagnose` | 126 | 留 | Workspace, query, or engine discovery. Language and agent infrastructure. | std | — |
| `edit-search` | 418 | 留 | Evolution runtime: candidates, gates, proposals, or the search protocol. Not an algorithm family. | std | — |
| `encoding` | 32 | 留 | Data or IO surface. No specific product protocol and no external program. | std | — |
| `engine-metrics` | 34 | 留 | Workspace, query, or engine discovery. Language and agent infrastructure. | std | — |
| `evo` | 454 | 留 | Evolution runtime: candidates, gates, proposals, or the search protocol. Not an algorithm family. | std | — |
| `evo-core` | 1109 | 留 | Shared candidate and ask/tell base. The 14 algorithm modules require it; it requires none of them. | std | — |
| `evo-lifecycle` | 817 | 留 | Evolution runtime: binding lifecycle policy over mutate:rebind and the hot-strategy/contract/gate loop. | std | — |
| `evo-meta` | 1212 | 留 | Evolution runtime: candidates, gates, proposals, or the search protocol. Not an algorithm family. | std | — |
| `exception` | 71 | 留 | R7RS or SRFI baseline. Language infrastructure, same release as Aura. | std | — |
| `extract` | 172 | 留 | Agent or LLM loop. Stays with Aura; it does not bind one vendor protocol. | std | — |
| `feedback` | 378 | 留 | Evolution runtime: candidates, gates, proposals, or the search protocol. Not an algorithm family. | std | — |
| `ffi` | 75 | 留 | C FFI host primitives. Toolchain, same release cadence as Aura. | std | — |
| `fs` | 85 | 留 | Data or IO surface. No specific product protocol and no external program. | std | — |
| `gate` | 644 | 留 | Evolution runtime: candidates, gates, proposals, or the search protocol. Not an algorithm family. | std | — |
| `hash` | 241 | 留 | R7RS or SRFI baseline. Language infrastructure, same release as Aura. | std | — |
| `heal` | 241 | 留 | Change and hot-update runtime. It sits on the mutation boundary, so it stays with Aura. | std | — |
| `hot-strategy` | 252 | 留 | Change and hot-update runtime. It sits on the mutation boundary, so it stays with Aura. | std | — |
| `hot-update` | 118 | 留 | Change and hot-update runtime. It sits on the mutation boundary, so it stays with Aura. | std | — |
| `hot-update-monitor` | 54 | 留 | Change and hot-update runtime. It sits on the mutation boundary, so it stays with Aura. | std | — |
| `hot-update-region` | 40 | 留 | Change and hot-update runtime. It sits on the mutation boundary, so it stays with Aura. | std | — |
| `hot-update-reload` | 58 | 留 | Change and hot-update runtime. It sits on the mutation boundary, so it stays with Aura. | std | — |
| `io` | 231 | 留 | Data or IO surface. No specific product protocol and no external program. | std | — |
| `iter` | 183 | 留 | R7RS or SRFI baseline. Language infrastructure, same release as Aura. | std | — |
| `json` | 58 | 留 | Data or IO surface. No specific product protocol and no external program. | std | — |
| `lazy` | 52 | 留 | R7RS or SRFI baseline. Language infrastructure, same release as Aura. | std | — |
| `list` | 378 | 留 | R7RS or SRFI baseline. Language infrastructure, same release as Aura. | std | — |
| `llm` | 713 | 留 | Agent or LLM loop. Stays with Aura; it does not bind one vendor protocol. | std | — |
| `math` | 242 | 留 | R7RS or SRFI baseline. Language infrastructure, same release as Aura. | std | — |
| `maybe` | 20 | 留 | R7RS or SRFI baseline. Language infrastructure, same release as Aura. | std | — |
| `mutate` | 537 | 留 | Change and hot-update runtime. It sits on the mutation boundary, so it stays with Aura. | std | — |
| `mutation-atomic` | 17 | 留 | Change and hot-update runtime. It sits on the mutation boundary, so it stays with Aura. | std | — |
| `net` | 61 | 留 | Data or IO surface. No specific product protocol and no external program. | std | — |
| `orch` | 607 | 留 | Agent or LLM loop. Stays with Aura; it does not bind one vendor protocol. | std | — |
| `parameter` | 58 | 留 | R7RS or SRFI baseline. Language infrastructure, same release as Aura. | std | — |
| `persist` | 49 | 留 | Data or IO surface. No specific product protocol and no external program. | std | — |
| `primitives` | 100 | 留 | Workspace, query, or engine discovery. Language and agent infrastructure. | std | — |
| `process` | 50 | 留 | Data or IO surface. No specific product protocol and no external program. | std | — |
| `prompt` | 77 | 留 | Agent or LLM loop. Stays with Aura; it does not bind one vendor protocol. | std | — |
| `proposer` | 1646 | 留 | Evolution runtime: candidates, gates, proposals, or the search protocol. Not an algorithm family. | std | — |
| `query` | 231 | 留 | Workspace, query, or engine discovery. Language and agent infrastructure. | std | — |
| `query-workspace` | 19 | 留 | Workspace, query, or engine discovery. Language and agent infrastructure. | std | — |
| `queue` | 54 | 留 | R7RS or SRFI baseline. Language infrastructure, same release as Aura. | std | — |
| `r7rs` | 233 | 留 | R7RS or SRFI baseline. Language infrastructure, same release as Aura. | std | — |
| `race` | 434 | 留 | Evolution runtime: candidates, gates, proposals, or the search protocol. Not an algorithm family. | std | — |
| `random` | 84 | 留 | Deterministic PRNG, not for security use. CSPRNG bytes are `random-bytes` in std/crypto (#5701). | std | — |
| `reasoner` | 491 | 留 | Embodied common-sense stdlib: deterministic forward-chain rules over std/world-state, conflict invariants and explanation traces. Pure Aura with .aura-type. | std | — |
| `record` | 73 | 留 | R7RS or SRFI baseline. Language infrastructure, same release as Aura. | std | — |
| `refactor` | 273 | 留 | Change and hot-update runtime. It sits on the mutation boundary, so it stays with Aura. | std | — |
| `regex` | 33 | 留 | Data or IO surface. No specific product protocol and no external program. | std | — |
| `rule` | 463 | 留 | Change and hot-update runtime. It sits on the mutation boundary, so it stays with Aura. | std | — |
| `safe-refactor` | 332 | 留 | Change and hot-update runtime. It sits on the mutation boundary, so it stays with Aura. | std | — |
| `schedule` | 470 | 留 | Data or IO surface. No specific product protocol and no external program. | std | — |
| `search` | 1084 | 留 | The one search protocol (init/step/best). The legacy swarm family leaves; this protocol stays. | std | — |
| `secret` | 360 | 留 | Credential store (#5417). Not a hash or signature primitive. Hashes, MACs and signature checks are std/crypto (#5701). | std | — |
| `set` | 189 | 留 | R7RS or SRFI baseline. Language infrastructure, same release as Aura. | std | — |
| `socket` | 53 | 留 | Data or IO surface. No specific product protocol and no external program. | std | — |
| `sort` | 64 | 留 | R7RS or SRFI baseline. Language infrastructure, same release as Aura. | std | — |
| `source-diff` | 294 | 留 | Evolution runtime: candidates, gates, proposals, or the search protocol. Not an algorithm family. | std | — |
| `spatial` | 703 | 留 | Embodied common-sense stdlib: SE(3)/quaternion transforms, tf-tree, AABB/Sphere/Capsule safety envelopes and scalar limits. Pure Aura with .aura-type. | std | — |
| `stack` | 32 | 留 | R7RS or SRFI baseline. Language infrastructure, same release as Aura. | std | — |
| `stats` | 308 | 留 | Workspace, query, or engine discovery. Language and agent infrastructure. | std | — |
| `string` | 302 | 留 | R7RS or SRFI baseline. Language infrastructure, same release as Aura. | std | — |
| `struct` | 66 | 留 | R7RS or SRFI baseline. Language infrastructure, same release as Aura. | std | — |
| `surface` | 45 | 留 | Workspace, query, or engine discovery. Language and agent infrastructure. | std | — |
| `synthesize` | 330 | 留 | Synthesize namespace: the test-driven LLM loop, template listing, and synthesize:pipeline, merged in #5710. Agent infrastructure, no vendor protocol. | std | — |
| `temporal-guard` | 268 | 留 | Embodied common-sense stdlib: mock-clock freshness, dwell/debounce windows, watchdog and bounded-history STL predicates. Pure Aura with .aura-type. | std | — |
| `test` | 293 | 留 | The std test harness. The edsl-test-harness shim was removed in #5710. | std | — |
| `text` | 53 | 留 | Thin wrapper over the host ac:* primitives (#5723) plus a pure reference. Same class as regex. | std | — |
| `time` | 21 | 留 | R7RS or SRFI baseline. Language infrastructure, same release as Aura. | std | — |
| `uuid` | 22 | 留 | Data or IO surface. No specific product protocol and no external program. | std | — |
| `validate` | 88 | 留 | Data or IO surface. No specific product protocol and no external program. | std | — |
| `validation` | 488 | 留 | Data or IO surface. No specific product protocol and no external program. | std | — |
| `vector` | 164 | 留 | R7RS or SRFI baseline. Language infrastructure, same release as Aura. | std | — |
| `verify` | 20 | 留 | Agent or LLM loop. Stays with Aura; it does not bind one vendor protocol. | std | — |
| `webhook` | 819 | 留 | Inbound HTTP stays until a std/http server exists (v0.3.10 nonblocking IO), then reimplement or drop. | std | — |
| `websocket` | 1352 | 留 | RFC 6455 server on the same tcp-listen and fiber path as webhook. Handshake is HTTP; frames stay on the socket. An upgraded socket can be adopted so HTTP and WebSocket share one port. No TLS. | std | — |
| `workspace` | 201 | 留 | Workspace, query, or engine discovery. Language and agent infrastructure. | std | — |
| `world-state` | 514 | 留 | Embodied common-sense stdlib: timestamped confidence/TTL fact store, scene graph, delta subscriptions and snapshots. Pure Aura with .aura-type. | std | — |
| `bytes` | 45 | 下沉 | Thin wrapper over the core bytes type: native U8 views, zero-copy slices, pinned memory for FFI. | core (std keeps the wrapper) | #5711 |
| `crypto` | 40 | 下沉 | Thin wrapper over core crypto:* primitives (pure C++26 SHA/HMAC/KDF/Ed25519 verify, getrandom). TLS and ciphers stay out (aura-tls). | core (std keeps the wrapper) | #5701 |
| `bytevector` | 61 | 下沉 | R7RS surface stays as a wrapper over std/bytes (the pinnable, zero-copy core type). | core (std keeps the wrapper) | #5711 |
| `vector-math` | 261 | 下沉 | f64 batch ops (dot, norm, axpy, cosine) are a hot path. The module stays as a wrapper, with a pure reference for differential tests. | core (std keeps the wrapper) | #5711 |

A new `lib/std/*.aura` fails `scripts/coverage/modules/stdlib_layering.py`
until it has a row here. A row whose module is gone fails the same check.

## Retired (#5710)

These names are no longer `lib/std` modules. The lists are `kStdRetired`
(forward, removed) and the moved rows of `kStdLeaving` (package) in
`src/compiler/std_retired.hh`; the layering check fails when they and this
table disagree, or when a retired name is back on disk or in the table above.

Each row records `since` (the version that moved the name) and `removed_in`
(the version that deletes the forward). The product version is
`kStdProductVersion` in `src/compiler/std_retired.hh` (0.3.16 for this tree).
`AURA_BUILD_VERSION` may be `dev` or `nightly`, so it is not the clock.
`AURA_STD_AS_OF=X.Y.Z` judges the table as of that version for one process.
A forward whose `removed_in` is still ahead of the current version loads and
prints one stderr line. When the current version is greater than or equal to
`removed_in`, `require "std/<name>"` fails. The error names the package and
`aura --migrate-std`. The layering check fails while a due row remains in
`kStdRetired`, `kStdLeaving`, or this table, and the failure names that row.

`aura --migrate-std PATH...` reports every `std/<moved module>` require as
`file:line:col`. `aura --migrate-std --write PATH...` rewrites the path to
`<package>/<module>` and adds a missing dependency to the nearest
`aura.toml`. An index version is used when the package is published;
otherwise the dependency is a path to this release's `lib/contrib/<package>`.
An existing dependency is left unchanged. Comments, strings, `|symbol|`s,
and quoted data stay byte for byte.

`AURA_STD_LEAVING=deny` or `--deny-std-leaving` turns the leaving-std warning
and the merged-into-std warning into errors, so a project CI run fails while
an old require remains.

A forwarded name that has not reached `removed_in` still loads and prints:

```
warning: std/<name> was merged into std/<target> (#5710); use <hint>
```

A removed name fails the `require`, and the failure names where it went.

A package name (#5707) has moved to `lib/contrib/<package>/<name>.aura`, laid
out as that package (`aura.toml` with `[package]`). From `since` until
`removed_in`, `(require "std/<name>")` still loads it from there and prints
the leaving-std warning above. `lib/contrib` is not on the std search path for
any other spec; a project uses the package through a path dependency, then
`(require "<package>/<name>")`. The module is judged as that package by the
capability check (#5700), not as std.

| name | kind | since | removed_in | now |
|------|------|-------|------------|-----|
| `synthesize-v2` | forward | 0.3.9 | 0.3.17 | `std/synthesize` |
| `pipeline` | forward | 0.3.9 | 0.3.17 | `std/synthesize` |
| `compat` | removed | 0.3.9 | 0.3.17 | engine forms: `(query :children (query :parent n))`, `(query :find name)`, `(query :by-marker m)` |
| `edsl-test-harness` | removed | 0.3.9 | 0.3.17 | `std/test` (`test-case` / `check`) |
| `ast-viz` | removed | 0.3.9 | 0.3.17 | `tools/ast-viz.aura` |
| `bench` | removed | 0.3.9 | 0.3.17 | `tests/bench/bench.aura` (with `tests/bench/bench-tasks.json`) |
| `abc` | package | 0.3.9 | 0.3.17 | `aura-evo-algos` (`lib/contrib/aura-evo-algos/abc.aura`, #5707) |
| `algo-select` | package | 0.3.9 | 0.3.17 | `aura-evo-algos` (`lib/contrib/aura-evo-algos/algo-select.aura`, #5707) |
| `ant` | package | 0.3.9 | 0.3.17 | `aura-evo-algos` (`lib/contrib/aura-evo-algos/ant.aura`, #5707) |
| `boids` | package | 0.3.9 | 0.3.17 | `aura-evo-algos` (`lib/contrib/aura-evo-algos/boids.aura`, #5707) |
| `fss` | package | 0.3.9 | 0.3.17 | `aura-evo-algos` (`lib/contrib/aura-evo-algos/fss.aura`, #5707) |
| `hyper-heuristic` | package | 0.3.9 | 0.3.17 | `aura-evo-algos` (`lib/contrib/aura-evo-algos/hyper-heuristic.aura`, #5707) |
| `moead` | package | 0.3.9 | 0.3.17 | `aura-evo-algos` (`lib/contrib/aura-evo-algos/moead.aura`, #5707) |
| `negative` | package | 0.3.9 | 0.3.17 | `aura-evo-algos` (`lib/contrib/aura-evo-algos/negative.aura`, #5707) |
| `pareto` | package | 0.3.9 | 0.3.17 | `aura-evo-algos` (`lib/contrib/aura-evo-algos/pareto.aura`, #5707) |
| `portfolio` | package | 0.3.9 | 0.3.17 | `aura-evo-algos` (`lib/contrib/aura-evo-algos/portfolio.aura`, #5707) |
| `pso` | package | 0.3.9 | 0.3.17 | `aura-evo-algos` (`lib/contrib/aura-evo-algos/pso.aura`, #5707) |
| `qd` | package | 0.3.9 | 0.3.17 | `aura-evo-algos` (`lib/contrib/aura-evo-algos/qd.aura`, #5707) |
| `surrogate` | package | 0.3.9 | 0.3.17 | `aura-evo-algos` (`lib/contrib/aura-evo-algos/surrogate.aura`, #5707) |
| `swarm` | package | 0.3.9 | 0.3.17 | `aura-evo-algos` (`lib/contrib/aura-evo-algos/swarm.aura`, #5707) |
| `cgen` | package | 0.3.9 | 0.3.17 | `aura-kir` (`lib/contrib/aura-kir/cgen.aura`, #5708) |
| `kir` | package | 0.3.9 | 0.3.17 | `aura-kir` (`lib/contrib/aura-kir/kir.aura`, #5708) |
| `kir-build` | package | 0.3.9 | 0.3.17 | `aura-kir` (`lib/contrib/aura-kir/kir-build.aura`, #5708) |
| `kir-gpu` | package | 0.3.9 | 0.3.17 | `aura-kir` (`lib/contrib/aura-kir/kir-gpu.aura`, #5708) |
| `kir-sched` | package | 0.3.9 | 0.3.17 | `aura-kir` (`lib/contrib/aura-kir/kir-sched.aura`, #5708) |
| `git` | package | 0.3.9 | 0.3.17 | `aura-git` (`lib/contrib/aura-git/git.aura`, #5709) |
| `mcp` | package | 0.3.9 | 0.3.17 | `aura-mcp` (`lib/contrib/aura-mcp/mcp.aura`, #5709) |
