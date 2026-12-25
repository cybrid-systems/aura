# src/orch/

Agent orchestration facade — `orch.h` · `agent_spawn.h` · `orch.ixx` (#1588).

## Aura language primitives (Issue #1588 / #2011)

| Primitive | Calling convention | Result |
|-----------|-------------------|--------|
| `(orch:spawn-agent name [thunk] [:attach-mailbox bool] [:high-water n] [:keepalive-interval-ms n] [:max-no-yield-ms n])` | `name` string; optional 0-arg thunk; optional keywords | hash `{ok, id, name, schema=1588, schema-2011, quota-exceeded[, error]}`; **quota reject → typed Aura error**. Production fail hashes add `deny-class` (`quota` / `bp-admit` / `schedule-gate` / `try-acquire` / `handoff` / `closed`) — Agents recover from that field; stats are dashboard-only (#3251). **Same-name reuse is denied before any spawn** while the old body is still live (`deny-detail=name-reuse-while-live`) or still owes reclaimed cleanup (`name-reuse-while-reclaimed-pending`, `cleanup-pending=#t`): join it, `wait_reclaimed_body`, or `abandon_reclaimed` first — a refused spawn consumes no quota and touches no existing slot. |
| `(orch:agent-poll name)` | Issue #2540 coop yield edge | hash `{ok, yielded, schema-2540}` — forces `Fiber::yield` when `max_no_yield_ms` window elapsed |
| `(orch:agent-join name [:timeout-ms n])` | name as registered at spawn | hash `{ok, status, wait-us, schema}` (`status` = ok/timeout/cancelled/invalid/**reclaimed** — Issue #2743); production adds `identity-plane="name-table"` (#3216). After production auto-wait Timeout, join hash + `orch:scope-resolve` / directory expose `lifecycle=reclaimed-pending` while the reservation is still held (#3220), and `cleanup-pending=#t` (#3272) — host **must** call `ensure_reclaimed_cleanup` (SSOT second-wait, #3087/#3245) or `wait_reclaimed_body` once the body exits; dtor (`~AgentHandle`) is the last resort that always releases the residual reservation (#3012). |
| `(orch:agent-send name payload)` | payload string/int/bool | hash `{ok, status, schema}` (`status` = ok/backpressure/closed); unknown agent → error. Issue #3442: resolve name-table first, then session-local `AgentScope::find` so `orch:scope-spawn` agents are reachable. Same-name in both planes: **name-table wins**. |
| `(orch:agent-recv name [:wait bool] [:timeout-ms n])` | default wait `#t` | hash `{ok, empty, payload, schema}` — same #3442 resolve as send. Production Guard-live → typed `status=recv-under-boundary` (#3673); C++ hosts use `agent_recv_result` / `agent_recv_safe` (RecvResult) instead of polling `agent_recv` nullopt (#4001). Soft quiet empty unchanged. |
| `(orch:parallel-intend tasks …)` | alias of `(parallel-intend …)` | same as parallel-intend batch hash |
| `(engine:metrics \"query:orch-module-stats\")` | stats facade | live `OrchModuleStats` (+ mailbox/parallel mirrors) |

### `parallel-intend` semantics (Issue #2081 / #2163 / #2746)

`(parallel-intend tasks ...)` runs tasks on a real fiber pool under `parallel_orch::parallel_intend`.
By default **Evaluator `apply_closure` is serialized** by a shared `std::mutex eval_mu` so
AST/mutate safety is preserved across fibers. The batch hash carries `eval-serialized=#t`
(and `schema-2081`) so Agents can introspect the contract.

#### Region concurrent mutate (Issue #2746 / #2724)

```scheme
(parallel-intend
  (vector (lambda () …mutate A…) (lambda () …mutate B…))
  :region-keys (vector 1 2)   ; distinct non-zero keys
  :timeout-ms 5000)
```

**Multi-agent mutate batches MUST supply `:region-keys`** (#3299, #2886
recommended path). Under `production_defaults`, a `!pure` multi-agent batch
with < 2 distinct non-zero `region_key`s is structured-denied
(`status=invalid`, `serialized-reason=missing-or-overlap-keys`) — no extra
host env (#3353; `eval_mu` is mutate-capable). Soft / Off and `:pure #t`
stay **Serialized** + observable (#3243). `AURA_PARALLEL_REQUIRE_REGION_KEYS=0`
is a soak/debug escape; `AURA_PARALLEL_REQUIRE_REGION_KEYS=1` denies every
production missing-keys batch.

- Per-task `region_key` is stamped into TLS for the task body.
- When region concurrency is enabled, `MutationBoundaryGuard::try_acquire`
  redirects to `try_acquire_for_region` so **disjoint** keys admit concurrent
  RegionExclusive Guards (#2724). Overlap / zero keys fall back to
  GlobalExclusive or structured reject (production).
- Pure path (`:pure #t`) is unchanged — pure-contract probe still fires;
  region admit does not claim transactional isolation.
- Batch hash: `region-concurrent-eligible`, `region-keys-supplied`,
  `region-concurrent-batches`, `schema-2746`.

| Aspect | Default (`:pure #f`) | `:pure #t` (Issue #2163) |
|--------|----------------------|---------------------------|
| Fibers | concurrent under `:max-concurrency` / FailurePolicy (`#1587`/`#2007`) | same |
| `Evaluator::apply_closure` | **serialized** via shared `eval_mu` | **unlocked** when pure path taken |
| Throughput | ~ sequential apply cost + scheduling | concurrent apply for pure thunks |
| Mutating thunks | safe (always locked) | task error `pure-contract-violated` (+ metric) |
| Batch hash | `eval-serialized=#t` | `eval-serialized=#f` when any unlocked pure apply; `schema-pure-parallel=2163` |
| **isolation-level** (Issue #2400) | `serialized` | `best-effort-pure` (never transactional; even if all tasks fallback-locked) |
| Forced lock | n/a | if mutation boundary already held → lock + `pure_fallback_locked_total` |

**isolation-level enum** (`isolation-level` on every batch hash, schema-2400 / #2886 / #2923):
`serialized` | `best-effort-pure` | `region-concurrent` | `none` (C++ TaskSpec-only path that never touches Evaluator).
SSOT: `aura::serve::parallel_orch::decide_isolation` (header-only); Aura `(parallel-intend)` does not re-derive the ternary.
Issue #3528: C++ `BatchResult` carries `isolation_level` / `region_concurrent_eligible` /
`distinct_nonzero_region_keys` (struct END). The Aura hash also exposes
`distinct-region-keys` (per-batch, not the process-global counter). No new `query:*`.

**Issue #3803 — AgentScope N-agents ≠ concurrent mutate:** Spawning N
`orch:scope-spawn` / `AgentScope::spawn` agents does **not** by itself enable
`IsolationLevel::RegionConcurrent`. Under production, multi-agent mutate
without ≥2 distinct non-zero `region_key`s stays **Serialized** (same
`decide_isolation` / `region_key_missing_serialized` SSOT as parallel-intend).
Optional `:region-key n` on `orch:scope-spawn` / `orch:spawn-agent` stamps
`AgentSpec.region_key` + fiber TLS during apply (#3728) so hosts can compose
with `parallel-intend :region-keys`. Optional `:region-keys` on
`orch:supervise-batch` forwards the same vector into TaskSpec / AgentSpec
(#4000) — missing keys stay **Serialized**; production + ≥2 distinct
non-zero keys takes the RegionConcurrent eval_mu skip as parallel-intend
(#3840) and stamps fiber TLS. Do not auto-invent keys. Join / supervise-batch
workflow hashes carry additive `isolation-level` + `region-key-missing` bool
(existing `region_key_missing_serialized_total` counter; **no new query key**).
Soft / Off / single-agent / `:pure` unchanged. No AgentRegistry / saga.

**Pure contract (caller guarantees + best-effort probe):**

```text
(parallel-intend tasks :pure #t :max-concurrency 4 :timeout-ms 5000)
;; default pure=#f → eval-serialized=#t (unchanged AC1)
```

1. **Caller guarantees** each thunk is free of mutate/AST write. Prefer **shallow**
   pure arithmetic / pure reads — deep concurrent recursion on a shared
   `Evaluator` can still race internal heaps (pure is not a full reentrant VM).
2. **Best-effort probe** (Issue #2163 + Issue #2634 hardening): after an unlocked apply,
   if `defuse_version` advanced, `total_mutations()` advanced,
   `workspace_generation()` advanced, or a mutation boundary is held, the
   task fails with error `pure-contract-violated` and
   `pure_contract_violated_total` advances (AC3). The #2634 snapshots
   catch indirect writers (engine:metrics, side caches, persistent
   TypeChecker reuse #2220) that don't bump defuse_version. Zero cost on
   `:pure #f` (the snapshot expressions short-circuit to literal 0 when
   `!pure_mode`). Does not roll back sibling concurrent pure applies —
   pure is not a transactional isolation level.
3. **Fallback lock**: if a mutation boundary is already held when a pure task starts,
   that task takes `eval_mu` and bumps `pure_fallback_locked_total`.
4. FailurePolicy / timeout / quota (`#2007` / `#1600`) are unchanged under pure (AC4).

Metrics (`query:orch-module-stats`, schema-2163):
`pure-parallel-batches-total`, `pure-parallel-tasks-total`,
`pure-contract-violated-total`, `pure-fallback-locked-total`.

For CPU-only pure work that must never touch the Evaluator, prefer direct
`serve::parallel_orch::parallel_intend` from C++ with custom `TaskSpec` bodies.

**Pitfalls (Issue #2230 — pure is best-effort, NOT isolation):**

The `:pure #t` contract is a *best-effort probe*, not a transactional isolation
level. Production Agents must NOT treat pure parallel as a full reentrant VM.
Documented footguns (locked by `tests/orch/test_parallel_intend_pure_contract`):

1. **Sibling concurrent pure applies are NOT rolled back.** If a pure task
   fails with `pure-contract-violated` mid-batch, the other pure tasks may
   have already partially executed (no atomicity). The batch hash reports
   per-task errors via `CollectAll` / `FailFast` — Agents that need
   all-or-nothing must use the default `:pure #f` (serialized) or
   `serve::parallel_orch::parallel_intend` from C++ with manual barriers.
2. **Deep concurrent recursion on a shared `Evaluator` can race internal
   heaps.** The best-effort probe (defuse_version / mutation boundary
   check) catches *most* AST writes but does NOT cover indirect mutation
   paths (e.g. `engine:metrics` writers, side-channel caches). For deep
   recursion, prefer `serve::parallel_orch::parallel_intend` from C++ with
   `TaskSpec` bodies that never touch the Evaluator.
3. **Three metric paths are independent, not coupled.** `pure_unlocked_applies`
   counts unlocked fast-path thunks; `pure_fallback_locked` counts
   forced-lock thunks (boundary already held); `pure_contract_violated`
   counts thunks that wrote AST post-apply. A healthy batch shows
   `unlocked > 0`, `fallback = 0`, `violated = 0`; non-zero values in any
   slot indicate the corresponding class of risk. The test suite
   (`tests/orch/test_parallel_intend_pure_contract`) locks all three
   paths with explicit ACs.
4. **Probe is NOT a transaction.** There is a small window between the
   `apply_closure` call and the post-apply `defuse_version` check where
   a runaway task could mutate state undetected. For Agent / host-thread
   orchestration that needs hard isolation, use the default `:pure #f`
   serialized path or the C++ `parallel_intend` with explicit locks.
5. **Production hardening (Issue #2662 + #2838):** under production
   defaults (and not Soft / `AURA_SANDBOX=off`), a pure-contract
   violation flips `batch_force_eval_mu` for the rest of the batch —
   subsequent pure tasks in that batch take `eval_mu` (fall back to
   `pure_fallback_locked`). Issue #2838 makes this the **production
   default** (effective force-lock on even when the process-wide
   `parallel_intend_force_lock_on_violation` atomic is false). Soft /
   sandbox=off stays off for throughput unless the host sets the
   atomic. Operator opt-out under production:
   `AURA_PARALLEL_INTEND_FORCE_LOCK=0`. Host-set `true` is always
   honored. It never promises transactional isolation, only that the
   *rest of the batch* serializes after the first violation. Best-
   effort hardening, not isolation. Counter:
   `parallel-intend-force-lock-default-applied-total` (schema-2838).
6. **Heap race example (Issue #2651):** overnight multi-fiber fanout
   exposed `string_heap` / pairs races under shared Evaluator (#2651
   fixed the hot path). Pure parallel is NOT a free pass — Agents
   treating `:pure #t` as "true parallel Aura" re-hit heap races as
   more structures are touched. Stress test for #2662 locks the no-
   SIGSEGV invariant under 8+ fibers × string/cons under parallel-intend.

Do not advertise `:pure #t` as a transactional isolation level in any
Agent-facing schema text. The issue's Phase C probe hardening (sampling
`total_mutations_` / workspace generation) is a follow-up if the probe
window proves too loose in production.

MVP scope is single-agent only (`scripts/coverage/modules/orch_mvp_scope.py --strict`). C++ entry points: `spawn_agent_with_mailbox`, `join_agent`, `agent_send`/`agent_recv`, `parallel_intend`. Production C++ recv under Guard-live must use `agent_recv_result` / `agent_recv_safe` (`RecvResult.status=recv-under-boundary`) — do not wait-retry on raw `agent_recv` nullopt (#4001). Soft quiet empty unchanged. `join_via_handoff` / `orch:join-via-token` check the Scheduler `source_live` flag before Fiber deref (`source-gone` when the source session is torn down, #4004).

### `AgentScope` (Issue #2083, default multi-agent supervision root)

`src/orch/agent_scope.h` provides the default scoped multi-agent supervision
root. **Always available** under `aura::orch` via `#include "orch/orch.h"`
(no `#define` required) — Issue #2226 promoted it from the opt-in
`AURA_ENABLE_AGENT_SCOPE` feature flag to the default documented surface.

```cpp
#include "orch/orch.h"   // pulls in agent_scope.h automatically

aura::serve::Scheduler sched(2);
// ... run scheduler ...

aura::orch::AgentScope scope(sched);
auto& h1 = scope.spawn({.name = "a", .body = [] { /* ... */ }});
auto& h2 = scope.spawn({.name = "b", .body = [] { /* ... */ }});

scope.cancel_all();                       // best-effort request_cancel
auto jr = scope.join_all(/*timeout_ms=*/5000); // mirror #2082 cancel+drain (default 2s)
// Issue #2153: JoinPolicy{.primary_ms, .drain_ms} for SLA-tuned cancel→release.
// Issue #2161: batch liveness (no global registry)
//   auto wr = scope.watch_all(/*stall_ms=*/50, StallPolicy::Cancel);
//   // wr.alive / stalled / done / closed / cancelled
// ~AgentScope: cancel + best-effort drain + reservation release.
```

Rules (per Issue #2083 AC4 / #2161 AC5 / #2226 / #2537):
1. **No** process-global registry (linter still forbids `AgentRegistry` /
   `global_agent_registry` / `conduct_parallel`). AgentScope is bound to
   an explicit `serve::Scheduler&` owner passed at construction — no static
   name table, no process-static agent map. **Evaluator `orch:spawn-agent`
   name bookkeeping is separate** (`OrchAgentNameTable` #2078) and not
   touched by AgentScope.
2. Scope destructor is the supervision root (cancel + best-effort drain +
   reservation release, mirroring `join_agents` #2082 contract).
3. Distinct from `OrchAgentNameTable` (#2078) and `parallel_intend` (#1587):
   - `OrchAgentNameTable`: per-Evaluator name bookkeeping for Aura
     primitives (`orch:spawn-agent` / `orch:agent-join`).
   - `parallel_intend`: short-lived batch thunks (no long-lived names).
   - `AgentScope`: long-lived named agents, parent-cancel + `join_all`
     + `watch_all` (#2161) semantics, bound to an explicit owner
     (Scheduler reference). Hierarchy (#2537) is an explicit tree of
     scopes (`parent_` / `children_` / `spawn_child`), still no global map.
   See **Identity planes (Issue #3216)** below — three planes plus
   observation-only `HandoffToken`, not a unified process-global table.

### Hierarchical AgentScope (Issue #2537)

Parent/child supervision tree without a global registry. Parent owns
children via `std::unique_ptr`; `parent_` is a non-owning back-pointer.

```cpp
aura::orch::AgentScope root(sched);
auto& worker_scope = root.spawn_child();   // parent owns child
worker_scope.spawn({.name = "w", .body = [] { /* ... */ }});
root.spawn({.name = "supervisor", .body = [] { /* ... */ }});

root.cancel_all();  // top-down: children first, then local handles
// ~AgentScope: cancel tree → destroy children (bottom-up drain) → join self
```

Cancel / destroy order:
1. **`cancel_all`**: recurse into children, then `request_cancel` on local handles.
2. **`~AgentScope`**: `cancel_all`, then `children_.clear()` (each child dtor
   drains its own handles), then join local handles.

Single-owner serial model (#2399) still applies per scope by default.
Opt-in `ScopeConcurrency::MutexGuarded` (#2976) serializes spawn / join /
cancel / watch / directory / find with a per-scope recursive mutex; default
`AgentScope(sched)` stays SingleOwner (zero lock). `watch_all` /
RestartN remain scope-local (no cross-scope restart map).

Regression: `tests/orch/test_agent_scope` (AC1-AC6 + #2161 watch_all);
`tests/orch/test_agent_scope_hierarchy` (hierarchy AC1-AC6).

### `AgentFailurePolicy` (Issue #2229, supervision surface)

`src/orch/agent_spawn.h` lifts the `FailurePolicy` (#2007) family
into the long-lived agent supervision surface. `AgentScope::watch_all`
takes an `AgentFailurePolicy` instead of the binary `StallPolicy`,
turning "kill on stall" into recoverable multi-agent coordination.

```cpp
#include "orch/orch.h"   // pulls in agent_spawn.h + agent_scope.h

aura::serve::Scheduler sched(2);
aura::orch::AgentScope scope(sched);
auto& h = scope.spawn({.name = "worker", .body = [] { /* ... */ },
                       .keepalive_interval_ms = 50});

// RestartN: on stall, stop helper → cancel body → join drain
// (via #2227 hard-reclaim). Production: if the body is still live
// after drain, defer replace (restart_deferred_body_live) — no
// same-name twin / uncounted reservation release (#4003). Soft:
// historical immediate replace. Optional backoff → spawn replacement
// under the same AgentSpec. Capped at max_restarts; circuit-like
// consecutive_stall_limit forces Cancel after that.
aura::orch::AgentFailurePolicy pol;
pol.on_stall = aura::orch::AgentFailureAction::RestartN;
pol.max_restarts = 3;
pol.consecutive_stall_limit = 3;
pol.restart_backoff_ms = 0;
auto wr = scope.watch_all(/*stall_ms=*/100, pol);
// wr.alive / stalled / done / closed / cancelled

// Metrics (query:orch-module-stats):
//   agent-restart-total             (re-spawns performed)
//   agent-restart-exhausted-total    (max_restarts OR circuit-open)
- attempt-errors: failed ATTEMPTS (a child that was restarted and then succeeded is counted here, not in err-count) - #4861
//   agent-consecutive-stall-total    (per-stall observation)
//   schema-2229 / issue-2229 / agent-failure-policy-wired
```

Rules (per Issue #2229 AC2-AC3):
1. **No** process-global registry (linter still forbids
   `AgentRegistry` / `global_agent_registry` / `conduct_parallel`).
2. RestartN is scoped to `attach_mailbox` / `keepalive_interval_ms > 0`
   agents (long-lived). Short-lived batch work still uses
   `serve::parallel_orch::parallel_intend` with the #2007
   `FailurePolicy` family. RestartN only replays `AgentScope::spawn`
   stored specs_ (copyable body); bare `spawn_agent_with_mailbox` /
   empty body skips (`restart-skipped-no-spec`) and production
   degrades to Cancel (#3250).
3. `on_join_fail` is `ReportOnly` by default (zero behaviour change).
   Issue #3052 wires `AgentScope::join_all(JoinPolicy, AgentFailurePolicy)`:
   Timeout / Cancelled honor RestartN / Throttle / Cancel; Reclaimed +
   still-running / deferred is never restart fuel (#2661).
   Issue #3208: production + **unset** policy injects Cancel (env
   `AURA_JOIN_FAIL_ACTION=report|cancel`). Soft / explicit ReportOnly
   stay ReportOnly. `orch:scope-join-all` hash exposes
   `on-join-fail-effective` and `join-fail-action-taken` (schema-3208).
4. Optional Phase C (`CircuitBreaker` mirror of #2007) is deferred
   — the `consecutive_stall_limit` cap is the simpler version of
   the same idea and ships in #2229.

### Cooperative yield contract (Issue #2540 + production default #2585)

Long-running LLM-style agent bodies that never yield starve cancel/steal/GC
and force residual hard-reclaim (#2227 / #2533). Optional **`AgentSpec.max_no_yield_ms`**
documents a cooperative budget; bodies call `agent_poll()` / `orch:agent-poll`
(or `note_agent_progress` / `orch:agent-touch`) so a `Fiber::yield` runs
when the window elapses.

```cpp
AgentSpec spec{.name = "worker", .max_no_yield_ms = 10};
spec.body = [] {
    for (;;) {
        if (g_current_fiber && g_current_fiber->is_cancel_requested())
            break;
        // work...
        (void)aura::orch::agent_poll(); // forced yield if window elapsed
    }
};
```

**Production default (Issue #2585):** when production defaults are active
(`AURA_SANDBOX != off`) and `max_no_yield_ms == 0`, `spawn_agent_with_mailbox`
injects a **50ms** default window so the cancel/steal/GC surface stays
alive even when an agent body forgets `agent_poll`. Explicit `> 0` still
wins. Opt out via env `AURA_AGENT_MAX_NO_YIELD_MS=0` to keep the zero-cost
`#2540` path; under `AURA_SANDBOX=off` (unit Soft) the default is never
applied (preserves unit-test ergonomics).

| Setting | Behaviour |
|---------|-----------|
| `max_no_yield_ms == 0` + `AURA_AGENT_MAX_NO_YIELD_MS=0` opt-out | identical to pre-#2540 (no coop state, poll no-op) |
| `max_no_yield_ms == 0` + `AURA_SANDBOX=off` (dev_off) | identical to pre-#2540 (zero-cost, unit Soft) |
| `max_no_yield_ms == 0` + production | **50ms default injected** (Issue #2585); coop state installed; `agent_no_yield_default_applied_total` bumped once |
| `max_no_yield_ms > 0` | spawn installs `AgentCoopYield`; poll yields after window |

Metrics: `agent-forced-yield-total`, `schema-2540`, `agent-max-no-yield-wired`,
`agent-no-yield-default-applied-total` (#2585, bumped once per default injection).
Complements residual force-safepoint (#2533): cooperate first, hard-reclaim second.

Regression: `tests/orch/test_agent_max_no_yield` (extends #2540 ACs with #2585 default
+ opt-out coverage; same binary, same `AURA_SANDBOX` env discipline).

### FailurePolicy ↔ AgentFailurePolicy bridge (Issue #2539)

Batch `serve::parallel_orch::FailurePolicy` (#2007) and long-lived
`AgentFailurePolicy` (#2229) stay separate surfaces. Issue #2539 adds a
**unidirectional** mapping so Agent frameworks can promote a batch policy
into a scope supervision policy without hand-rolled switch tables.

```cpp
#include "orch/orch.h"

// From FailurePolicy enum:
auto pol = aura::orch::to_agent_policy(
    aura::orch::FailurePolicy::RetryN, /*max_restarts=*/3);

// From ParallelPolicy (uses resolved_failure_policy + max_retries /
// consecutive_fail_limit / retry_backoff_ms):
aura::orch::ParallelPolicy pp;
pp.failure_policy = aura::orch::FailurePolicy::CircuitBreaker;
pp.consecutive_fail_limit = 5;
auto pol2 = aura::orch::to_agent_policy(pp);
// pol2.on_stall == Cancel, consecutive_stall_limit == 5

scope.watch_all(/*stall_ms=*/100, pol);
```

| Batch `FailurePolicy` | → `AgentFailurePolicy` |
|----------------------|-------------------------|
| `FailFast` | `on_stall = Cancel` |
| `CollectAll` | `on_stall = ReportOnly` |
| `RetryN` | `on_stall = RestartN` **and** `on_join_fail = RestartN`, `max_restarts` from arg / `pp.max_retries` |
| `CircuitBreaker` | `on_stall = Cancel`, `consecutive_stall_limit` from arg / `pp.consecutive_fail_limit` |

Semantic boundary:
1. **Batch** policies govern body-error admit/retry under `parallel_intend`.
2. **Agent** policies govern stall response under `AgentScope::watch_all`
   and join-fail response under `AgentScope::join_all` (#3052).
3. **RestartN** is only meaningful for long-lived agents with keepalive;
   `max_restarts = 0` disables re-spawn (cap at zero).
4. **Not calling the bridge leaves #2007 / #2229 defaults unchanged** (AC3).
5. Supervised-batch / workflow-apply sugar is shipped as `orch:supervise-batch`
   (Aura prim) and `aura::orch::apply_workflow` (C++ helper) — see
   [supervised-batch (Issue #2852)](#supervised-batch-issue-2852).

Regression: `tests/orch/test_failure_policy_bridge` (mapping table);
`tests/orch/test_agent_failure_policy` (#2229 unchanged).

### WorkflowFailurePolicy composition (Issue #2756)

Host-facing composition of **batch** `FailurePolicy` (#2007) + **supervision**
`AgentFailurePolicy` (#2229) + residual/reclaim preference into one contract
for the common production shape:

```text
parallel_intend (fan-out) → AgentScope (long-lived) → residual / reclaim
```

```cpp
#include "orch/orch.h"

// FailFast batch → Cancel on stall; residual Report (default).
auto w = aura::orch::compose_workflow_policy(
    aura::orch::FailurePolicy::FailFast);

// RetryN → RestartN with max_restarts=3; residual Cancel preference.
auto w2 = aura::orch::compose_workflow_policy(
    aura::orch::FailurePolicy::RetryN,
    aura::orch::ResidualReclaimPreference::Cancel,
    /*max_retries=*/3);

// Project onto existing surfaces (defaults unchanged when unused):
auto pp = aura::orch::to_parallel_policy(w2);   // parallel_intend
auto ap = aura::orch::to_agent_policy(w2);      // AgentScope::watch_all
// residual preference is advisory — does not change #2661 hard-reclaim:
if (aura::orch::residual_prefers_cancel(w2)) { /* host cancel path */ }
aura::orch::note_workflow_residual_reclaim_under_policy(w2); // observe only
```

### Supervised-batch (Issue #2852)

One-shot **workflow apply** that maps a composed `WorkflowFailurePolicy` onto
the **batch** + **scope watch** + **residual observe** surfaces without
inventing a global registry or saga log. Hosts stay in control of fibers,
agents, and reclaim (#2661).

```cpp
#include "orch/orch.h"
#include "serve/scheduler.h"

aura::serve::Scheduler sched;
aura::orch::AgentScope scope; // per-Evaluator scope (no global map).

auto w = aura::orch::compose_workflow_policy(
    aura::orch::FailurePolicy::RetryN,
    aura::orch::ResidualReclaimPreference::Cancel,
    /*max_retries=*/3);

std::vector<aura::serve::parallel_orch::TaskSpec> tasks = { /* … */ };
auto out = aura::orch::apply_workflow(
    sched, scope, std::span<const aura::serve::parallel_orch::TaskSpec>(tasks),
    w,
    /*stall_timeout_ms=*/1000,
    /*watch_scope=*/true);

// Phase A — parallel_intend under to_parallel_policy(w).
// Phase B — scope.watch_all under to_agent_policy(w) (scope-local only).
// Phase C — when BatchResult.status != Ok OR watch.stalled > 0,
//          note_workflow_residual_reclaim_under_policy is bumped.
//          (#2661 Reclaimed cleanup is NOT modified.)
// Additive metric: g_orch_module_stats.workflow_apply_total bumps once
// per call (counter only — no-op for callers that never call apply_workflow).
```

Aura entry point:

```text
(orch:supervise-batch tasks policy [:stall-timeout-ms n] [:watch-scope bool] [:region-keys vec])
   → hash {ok, ok-count, err-count, status, residual-observed, schema-2852,
           isolation-level, eval-serialized, region-key-missing, schema-4000}
```

Defaults: `stall_timeout_ms=0`, `watch_scope=true`. Optional `:region-keys`
is host-supplied only (#4000); omitting it keeps `region_key=0` Serialized.

Issue #4723: the default `:watch-scope #t` arm spawns the closures as
batch-child `AgentSpec` bodies (empty Phase A, #3726), so `ok-count` /
`err-count` / `status` are projected from a per-body outcome tally and the
prim **joins the child on every face** (Soft included) before returning:
`status=partial` when a body errored, `status=timeout` + `ok=#f` when a body
is still live after the wait budget (`max(:stall-timeout-ms,
kDefaultJoinDrainMs)`). A body that never applied (closure reclaimed / gate
skip) counts as an error, never as a silent ok.
Soft / sandbox=off never hard-denies beyond the existing `watch_all` /
`parallel_intend` gates (AC6). Issue #3495: the Aura prim calls
`apply_workflow` (policy hash is not dropped; `residual-action` is the
helper string). Regression: `tests/orch/test_failure_policy_bridge`
(extended in-place per #81967 — adds `ac2852_*` / `ac3495_*` / `ac4000_*`
tests).

| Compose input | Batch (`to_parallel_policy`) | Agent (`to_agent_policy`) |
|---------------|------------------------------|---------------------------|
| `FailFast` | `FailurePolicy::FailFast` | `on_stall = Cancel` |
| `CollectAll` | `CollectAll` | `on_stall = ReportOnly` |
| `RetryN` | `RetryN` + `max_retries` | `on_stall = RestartN` |
| `CircuitBreaker` | `CircuitBreaker` + limit | `on_stall = Cancel` + consecutive limit |

Rules:
1. **Not calling compose leaves #2007 / #2229 / #2539 defaults unchanged** (AC1).
2. Residual preference is **advisory under Soft / Report / Defer** — #2661
   reclaim / deferred cleanup mechanics are not altered. Production +
   explicit `Cancel` / `JoinDrain` runs `cancel_all` + short `join_all`
   (#3206). Hosts observe via `workflow-residual-reclaim-under-policy-total`
   and `residual-action`.
3. Counters on `query:orch-module-stats`: `workflow-compose-total`,
   `workflow-retry-total`, `workflow-circuit-open-total`,
   `workflow-residual-reclaim-under-policy-total`, `schema-2756` (AC3).
4. **No** process-global registry; MVP scope linter still green (AC6).

Regression: `tests/orch/test_failure_policy_bridge` (`ac2756_*`).

### Aura surface: `orch:compose-workflow` (Issue #2843)

#2756 shipped C++ composition only. #2843 adds the Aura prim so denseness
hosts (Aether/Hermes stdin, `lib/std/orchestrator`) can compose without
hand-wiring switch tables:

```text
(orch:compose-workflow batch-policy
   [:residual 'report|'cancel|'defer]
   [:max-retries n]
   [:consecutive-fail-limit n]
   [:retry-backoff-ms n])
  → hash {
      ok,
      batch-policy / failure-policy,   ; parallel-intend kwargs
      max-retries, consecutive-fail-limit, retry-backoff-ms, fail-fast,
      policy / on-stall,               ; scope-watch kwargs
      max-restarts, consecutive-stall-limit, restart-backoff-ms,
      residual, residual-action, residual-cancel, residual-defer,  ; #3206
      schema-2756, schema-2843, schema-3206, wired
    }
```

Apply without duplicating mapping tables:

```text
(define pol (orch:compose-workflow 'retry-n :residual 'cancel :max-retries 3))
(parallel-intend tasks :workflow pol)
(orch:scope-watch :workflow pol :stall-ms 1000)
```

Parity with C++ `to_agent_policy` / `to_parallel_policy` (AC1). Residual is
**advisory under Soft / Report** — does not alter #2661 reclaim (AC2).
Production + explicit cancel/join-drain acts (#3206). Soft never hard-denies
(AC3). Unused path leaves #2007 / #2229 / #2539 / #2756 defaults (AC1).

Counters on `query:orch-module-stats`: `workflow-compose-aura-total` (+
existing `workflow-compose-total` from C++ compose), `schema-2843`.

MVP scope linter remains green (no `AgentRegistry` / `conduct_parallel`).

Regression: `tests/orch/test_failure_policy_bridge` (`ac2843_*`).

### Multi-stage workflow (Issue #2974)

Ordered **DAG stages** over `parallel_intend` + optional `AgentScope::watch_all`
+ residual observe-only. Elevates one-shot `apply_workflow` / `orch:supervise-batch`
into plan → fan-out → reduce → verify without a global registry or saga log.

```cpp
#include "orch/orch.h"

aura::serve::Scheduler sched;
aura::orch::AgentScope scope(sched);

auto s1 = aura::orch::make_workflow_stage({}, aura::orch::FailurePolicy::CollectAll);
auto s2 = aura::orch::make_workflow_stage({}, aura::orch::FailurePolicy::FailFast);
s2.stop_on_batch_fail = true;
aura::orch::WorkflowStage stages[] = {s1, s2};
auto r = aura::orch::run_workflow(sched, scope, stages);
// r.stages_ok / r.stages_failed / r.stopped_at (0 = completed all)
// Residual: note_workflow_residual_reclaim_under_policy only (#2661 unchanged).
```

Aura:

```text
(orch:run-workflow stages
   [:residual 'report|'cancel|'defer])
  → hash {ok, stages, stages-ok, stages-failed, stopped-at,
          residual-observed, schema-2974}
```

Each stage hash: `tasks` + optional `:failure-policy` / `:max-concurrency` /
`:timeout-ms` / `:watch-scope` / `:stop-on-fail`. Per-stage policy projection
reuses `compose_workflow_policy` (#2539 / #2756). Unused callers keep
`#2007` / `#2229` / `#2852` defaults.

Counters on `query:orch-module-stats`: `workflow-run-total`,
`workflow-stage-fail-total`, `schema-2974` (compose / apply counters preserved).

Regression: `tests/orch/test_failure_policy_bridge` (`ac2974_*`).

### `agent-ask` / `agent-reply` (Issue #2231 / #2401 / #2538, cross-agent request/response)

Standardized request/response channel between agents without a process-global
registry (per #1966). Builds only on existing `MultiFiberMailbox` + the
Evaluator name table (per #2078). Issue #2401 adds the standard **worker
reply** path. Issue #2538 upgrades correlation to **typed fields** on
`MailMessage` (`kind` + `correlation_id`) while dual-writing the legacy
text prefixes for compatibility.

```cpp
#include "orch/orch.h"   // pulls in agent_spawn.h

// Worker: prefer try_parse_ask (typed) or agent_reply (stamps kind+corr).
// agent_ask registers corr_id → per-ask reply mailbox (pending table, not
// AgentRegistry). agent_reply(corr, body) looks it up and pushes.
auto& b = scope.spawn({.name = "worker", .body = [&] {
    // auto m = mailbox->recv(...);
    // if (auto ask = aura::orch::try_parse_ask(*m))
    //     aura::orch::agent_reply(ask->correlation_id, response);
}});
aura::orch::AskResult r = aura::orch::agent_ask(b, "ping", /*timeout_ms=*/5000);
// r.ok / r.status ("ok" | "timeout" | "no-mailbox" | "malformed")
// r.payload / r.correlation_id

// Aura
// (orch:agent-ask name payload [:timeout-ms n])
//   → hash {ok, status, payload, correlation-id, schema-2231, schema-2538}
// (orch:agent-reply corr payload)
//   → hash {ok, status, schema-2401, schema-2538}
```

Rules (per Issue #2231 / #2401 / #2538):
1. **No** process-global agent registry (MVP linter still forbids
   `AgentRegistry` / `global_agent_registry` / `conduct_parallel`).
   **Typed correlation (#2538):** `MailMessage.kind` ∈ {Ask, Reply} +
   `correlation_id` — ask↔reply match does **not** require parsing payload
   text. Legacy dual-write: `"ask:<id>:<body>"` / `"reply:<id>:<body>"`.
   A short-lived **pending-ask table** (corr → reply mailbox) is not an
   agent map — entries exist only for the ask wait window.
2. **Worker must call `agent_reply`** (C++ or `orch:agent-reply`) so
   payloads are well-formed and dest lookup is correct. Hand-rolled
   legacy prefixes still work if pushed to the same pending mailbox
   (`kind=Normal`, `correlation_id=0` + `reply:<id>:` text).
3. **Per-ask temp reply mailbox** — unique per ask (AC5 interleave safety).
4. **Match order on asker** — typed (`kind=Reply` + matching corr) first,
   then legacy text prefix. Non-matching → `status="malformed"`.
5. **`agent_reply` structured fail** — unknown corr / closed mailbox /
   backpressure → `ok=#f` with status (`unknown-corr` | `closed` |
   `backpressure`); no hang.
6. **Backpressure on ask push** → `status="timeout"` + `agent_ask_timeout_total`.
7. **Process atomic correlation id** — monotonic within process lifetime.

Metrics (`query:orch-module-stats`, schema-2231 / schema-2401 / schema-2538):
- `agent-ask-total` — successful Ok returns.
- `agent-ask-timeout-total` — wait-window expirations (incl. BP at push).
- `agent-reply-total` — successful reply pushes (#2401).
- `agent-reply-fail-total` — unknown-corr / closed / backpressure (#2401).
- `agent-ask-typed-match-total` — Ok matches via typed fields (#2538).
- `agent-reply-typed-total` — replies that stamped kind+corr (#2538).
- `agent-ask-typed-corr-wired` — sentinel 1.

See [`docs/architecture.md`](../../docs/architecture.md) · [`docs/wire-formats.md`](../../docs/wire-formats.md) §10.

### `orch:scope-*` AgentScope supervision (Issue #2588)

Aura language surface for the C++ `AgentScope` (#2083 / #2161 / #2537) — multi-agent supervision root bound to Evaluator/session, **no process-global registry** (MVP linter still forbids `AgentRegistry` / `global_agent_registry` / `conduct_parallel`). Name bookkeeping remains `OrchAgentNameTable` only where `orch:spawn-agent` already registers; the scope is a handle container, not an agent map.

```aura
(orch:scope-spawn name [body]
                  [:keepalive-interval-ms n] [:max-no-yield-ms n]
                  [:bp-admit-threshold n] [:bp-scope-id s]
                  [:producer-bp-budget n] [:mailbox-credit n]
                  [:attach-mailbox bool] ...)
(orch:scope-watch [:stall-ms n]
                  [:policy 'cancel|'report-only|'restart-n]
                  [:max-restarts n]
                  [:consecutive-stall-limit n]
                  [:restart-backoff-ms n])
(orch:scope-join-all [:timeout-ms n] [:drain-ms n])
(orch:scope-cancel-all)
```

Semantics:
1. **Per-Evaluator scope** — `g_evaluator_agent_scopes()` keyed by `Evaluator*`
   (typed as `void*` in the header to avoid circular include with
   `compiler/evaluator.h`). Each Evaluator has its own `AgentScope`; the
   storage map is process-level but the SCOPE objects themselves are
   per-Evaluator and do **not** become a global agent map.
2. **Handles live in scope** — `orch:scope-spawn` pushes the new
   `AgentHandle` to the scope's `handles_` vector. Destructor /
   `orch:scope-join-all` = cancel + drain + reservation release (#2155 /
   #2009 no-leak contract). After `join_all` empties the scope the
   per-Evaluator slot is dropped (fresh `scope-spawn` re-creates).
3. **`orch:scope-watch`** — maps to `AgentScope::watch_all(stall_timeout_ms,
   AgentFailurePolicy)`. `RestartN` re-spawns under the same `AgentSpec`
   (#2229 sibling) and needs `keepalive-interval-ms > 0` (mailbox keepalive
   or ProgressClock + `orch:agent-touch`); keepalive=0 is Closed and
   production surfaces `restart-skipped-no-spec` rather than a silent
   restart (#3730 / #3250). Production drain-before-replace: live body
   after drain defers (`restart-deferred-body-live`); mailbox depth on
   the Done-path replace is `restart-mailbox-dropped` (#4003). Soft keeps
   historical immediate replace. Counts: alive / stalled / cancelled / done /
   closed / restart-count (incremental from RestartN bumps on the same
   watch call).
4. **Hierarchy addressing (#2537 / #2631 / #3444)** — `orch:scope-child`
   returns `child-index` / `scope-path` matching `directory_snapshot`
   (`"0"`, `"0/1"`). `orch:scope-spawn` / `watch` / `join-all` /
   `scope-resolve` accept optional `:path` / `:child-index` resolved via
   `child_at` on the same per-Evaluator root. Omit path = today's root.
   HardDeny / dangling scheduler on `scope-child` → `ok=#f` (never the
   parent stub). Not a second Evaluator map and not a global registry.
5. **Not a global registry** — `scripts/coverage/modules/orch_mvp_scope.py` still
   rejects `AgentRegistry` / `global_agent_registry` / `conduct_parallel`.
   The map `g_evaluator_agent_scopes()` is storage only; the `AgentScope`
   objects inside it are per-Evaluator. Name→handle **ownership** stays
   in `Evaluator::agent_names_` (`orch:spawn-agent` put-on-ok). Message
   prims (`orch:agent-send` / `recv` / `ask` / `agent-join`) resolve that
   table first, then `AgentScope::find` (#3442) — resolve fallback, not a
   second owning put. The scope does not duplicate reservation ownership.

6. **join-all budget (#4724)** — `:timeout-ms` bounds the WHOLE call
   (primary wait + the cancel/drain that follows a non-Ok join); the 2 s
   default drain is folded into that deadline unless `:drain-ms` is
   passed explicitly. `orch:scope-cancel-all` arms `Fiber::request_cancel`,
   which the `fiber:yield` safepoint consumes, so a cooperatively
   yielding body stops at its next yield (a body that never yields is
   only reclaimed by the documented #2153 limitation).
7. **spawn pins its body closure (#4725 / #4726)** — `orch:scope-spawn` /
   `orch:spawn-agent` hand the closure id to `AgentSpec`, and
   `spawn_agent_with_mailbox` pins it through the evaluator pinned-closure
   watermark (#4697 / #4698 SSOT) from the spawn call until the body has
   applied it. Without that pin a spawn issued right after
   `orch:supervise-batch` / `orch:run-workflow` could lose its first K
   bodies to the #4713 tree-walker reclaim while join-all reported ok.
Hash results (AC3):
- `orch:scope-spawn` → `{ok, id, name, schema=2588, schema-2083, schema-2161, status}`
- `orch:scope-watch` → `{ok, alive, stalled, cancelled, done, closed, restart-count, policy, schema=2588, schema-2161, schema-2229}`
- `orch:scope-join-all` → `{ok, status, wait-us, drain-ms, schema=2588, schema-2083, schema-2153}`
- `orch:scope-cancel-all` → `{ok, cancelled-count, schema=2588, schema-2083, schema-2161}`

Metrics (`query:orch-module-stats`, schema-2588):
- `scope-spawn-total` — `orch:scope-spawn` invocations.
- `scope-watch-total` — `orch:scope-watch` invocations.
- `scope-watch-restart-count` — RestartN re-spawns (#2229 sibling, additive).
- `scope-join-all-total` — `orch:scope-join-all` invocations.
- `scope-cancel-all-total` — `orch:scope-cancel-all` invocations.
- `scope-dropped-total` — scopes dropped after join_all (empty scope released).
- `orch-scope-wired` — sentinel 1.

Regression: `tests/orch/test_orch_scope` (Aura prims + scope lifecycle).
`scripts/coverage/modules/orch_mvp_scope.py` (reintroduction guard) is unchanged
but the new surface introduces no removed-identifier symbols.

See [`docs/architecture.md`](../../docs/architecture.md) § multi-agent.

### `orch:agent-directory` session directory (Issue #2751)

Session-scoped **read-only** directory of agents currently owned by the
calling Evaluator's `AgentScope` (and optional descendants under hierarchy
#2537). Commercial multi-agent hosts use this for dashboards / ask routing /
supervision without reintroducing a process-global registry.

```aura
(orch:agent-directory)                              ; all agents, incl. descendants
(orch:agent-directory :alive-only #t)                ; drop done/cancelled
(orch:agent-directory :name-prefix "worker-")        ; name prefix filter
(orch:agent-directory :include-descendants #f)       ; root scope only
```

Semantics:
1. **Per-Evaluator only** — walks `g_evaluator_agent_scopes()[Evaluator*]`
   handles (and child scopes when `:include-descendants #t`, default). Never
   process-wide. Empty session (no prior `orch:scope-spawn`) →
   `{ok=#t, agents=#(), count=0, scopes-visited=0}`.
2. **Best-effort snapshot** — consistent with `handles()` at call time; **not**
   transactional with concurrent spawn (document + AC2). Soft / sandbox never
   denies.
3. **C++ helper** — `AgentScope::directory_snapshot(AgentDirectoryFilter)`
   returns `AgentDirectorySnapshot` (`name` / `id` / `status` / `scope-path`
   / `reclaimed_deferred` / `must_wait_reclaimed`). Root agents use
   `scope-path="root"`; child indices use `"0"`, `"0/1"`, …
4. **Not a global registry** — MVP linter still forbids `AgentRegistry` /
   `global_agent_registry` / `conduct_parallel`. No new process-static agent
   map; storage stays the existing per-Evaluator scope slot.
5. **Three-plane Reclaimed (#3527)** — directory status is `reclaimed` when
   the handle is deferred / fiber reclaimed-not-done (same as
   `orch:scope-resolve`). Rows also carry `must-wait-reclaimed` /
   `reclaimed-deferred` so a dashboard cannot show `alive` while a
   same-name put is blocked. No new `query:*`.

Hash result (AC3):
- `{ok, agents, count, scopes-visited, schema=2751, schema-2751, schema-2588,
   schema-2537, schema-2083, issue-2751}`
- each `agents[i]` → `{name, id, status, scope-path, ok, schema=2751,
   must-wait-reclaimed, reclaimed-deferred}`
  (`status` ∈ `alive` | `done` | `cancelled` | `spawn-failed` | `unknown` |
  `reclaimed`)

### `orch:scope-resolve` live name lookup (Issue #2926)

**Live** session-local resolve (not a directory snapshot). Returns a structured
hash for one name on the calling Evaluator's `AgentScope` tree.

```aura
(orch:scope-resolve "worker-1")
(orch:scope-resolve "child-agent" :include-descendants #t)  ; default #t
(orch:scope-resolve "missing")  ; → ok=#f, status="not-found"
```

Semantics:
1. **C++** — `AgentScope::find(name, include_descendants)` → `AgentHandle*` (or null).
2. **Best-effort** against current `handles_` (same serial-owner model as directory).
3. After `scope-join-all`, handle may remain with `status=done|cancelled`; after the
   per-Evaluator scope slot is dropped, resolve returns `not-found`.
4. **No global registry** — storage stays the existing per-Evaluator scope slot.

Metrics: `scope-resolve-total`, `scope-resolve-miss-total`, `schema-2926`.

Metrics (`query:orch-module-stats`):
- `agent-directory-total` — prim invocations.
- `agent-directory-entries-total` — sum of entry counts returned.
- `agent-directory-wired` — sentinel 1.
- `schema-2751` / `issue-2751` — 2751.

Regression: `tests/orch/test_orch_scope` (#2751 AC block) + C++ hierarchy
coverage via `AgentScope::directory_snapshot` in the same suite.

### Identity planes and HandoffToken boundary (Issue #3216)

Session-local multi-agent identity is three planes, not a process-global
table (MVP linter still forbids `AgentRegistry` / `global_agent_registry` /
`conduct_parallel`):

| Plane | Authority | Aura surface |
|-------|-----------|--------------|
| `name-table` | per-Evaluator `OrchAgentNameTable` / `agent_names_` | `orch:spawn-agent` / `orch:agent-join` |
| `scope-handle` | `AgentScope::handles_` (supervision) | `orch:scope-resolve` |
| `directory` | `directory_snapshot` (read-only projection; #3527 Reclaimed flags) | `orch:agent-directory` |

Issue #3442: `orch:agent-send` / `recv` / `ask` / `agent-join` resolve
**name-table first, then `AgentScope::find`** on the same Evaluator
(intra-session message plane). Not a plane merge, not a second registry,
not a session-spanning workflow. Same-name in both planes: **name-table
wins**. Do not auto-put scope handles into the name table (`AgentHandle`
is move-only; reservation stays with the scope). Cross-Evaluator send
stays HandoffToken observation-only.

Cross-Evaluator: `HandoffToken` + `join_via_handoff` / `orch:join-via-token`
is **observation-only** — no ownership move, no reservation transfer, no
session-spanning workflow. `handoff-token-present` is an additive flag, not
a fourth identity plane. There is no `orch:resolve-via-token` (SlimSurface).

Production hashes (`typed_audit::production_defaults_active`):
- `orch:agent-join` → `identity-plane="name-table"` (miss: `status=invalid`)
- `orch:scope-resolve` → `identity-plane="scope-handle"` (miss: `status=not-found`)
- `orch:agent-directory` → `identity-plane="directory"`
- `orch:join-via-token` → `handoff-token-present` (`#t` if token staged) plus
  existing `still-running` when the source body has not exited
- `query:orch-module-stats` → `schema-3216` / `identity-plane-wired`

Soft / Off: those identity keys are absent (one load of
`production_defaults_active`, zero extra intern). Concurrent
`directory_snapshot` during `join_all` stays HardDeny under production
(#2946 / #2777).

### Multi-agent domain inventory: session-local vs cross-Evaluator (Issue #4117)

Inventory of what the orch surface supports today, so hosts and Agents do
not over-infer from a successful cross-Evaluator observation:

1. **Session-local (one Evaluator) is the supported multi-agent domain.**
   `AgentScope` + `orch:scope-spawn` over the three identity planes
   (#3216) run long-lived multi-agent workloads — supervision
   (`watch_all` / `join_all`), mailboxes, reservations — entirely inside
   one Evaluator/session.
2. **Cross-Evaluator `orch:join-via-token` / `join_via_handoff` is
   observation-only (#3273 ceiling).** A successful join *observes* the
   source-owned body: no ownership move, no source reservation release,
   no mailbox detach, no name move into the importer table. Aura hashes
   stay `observation-only` / `ownership="source"` /
   `reservation-held-by-source` on every result. Hosts must not infer
   ownership transfer from an observation; the source-side `join_agent` /
   scope exit remains the only Done-path cleanup owner (imported proxies
   are not a second join owner, #3930).
3. **Cross-scope directory is caller-passed spans** (#3125 below):
   `cross_scope_directory(std::span<AgentScope* const>)` merges only the
   scopes the caller hands it, in the same process — no process-global
   walk, no global directory service.
4. **No global registry.** `AgentRegistry` / `global_agent_registry` /
   `conduct_parallel` stay forbidden (MVP linter); no second orch model,
   no saga layer on top of the handoff observation path.
5. **Open product question:** whether session-local multi-agent is
   sufficient for the product. A cross-Evaluator ownership-move design
   would be an explicit follow-up product decision — this inventory asks
   the question (capability FAQ / oracle only), it does not add the
   capability.

Regression: `tests/orch/test_join_drain_reclaim` (#4117 AC1–AC4 block
after the #3273 block).

### `orch:cross-scope-directory` merge (Issue #3125)

C++ helper that joins N per‑Scope directory snapshots into a single
cross-scope directory merge. Caller passes an explicit
`std::span<AgentScope* const>` (no process-global registry walk). The
merge applies one `CrossScopeFilter` (alive_only / name_prefix /
source_scope_paths allow-list / dedup_by_name) and labels every
surviving entry with the source's `bp_scope_id()` (`source_path`) and
the input span index (`source_seq`). Per-source relative
`scope_path` is preserved so existing `#2751` readers keep working
after a merge.

Cross-scope directory merge contract: each `CrossScopeEntry` in the
returned `CrossScopeSnapshot::entries` carries the per-entry fields
(`name` / `id` / `status` / `scope_path`) plus the cross-scope source
labels (`source_path` / `source_seq` / `ok`); the snapshot aggregates
`scopes_visited` (sum across sources), `sources_count` (input span
size), and `entries_dropped` (filtered-out count).

```cpp
#include "orch/orch.h"   // pulls in agent_scope.h automatically

aura::serve::Scheduler sched(2);
aura::orch::AgentScope root(sched);
aura::orch::AgentScope worker_scope(sched);   // independent peer scope

root.spawn({.name = "supervisor", .body = [] { /* ... */ }});
auto& w = root.spawn_child();
w.spawn({.name = "worker-A", .body = [] { /* ... */ }});
w.spawn({.name = "worker-B", .body = [] { /* ... */ }});
worker_scope.spawn({.name = "peer-X", .body = [] { /* ... */ }});

// Cross-scope merge: caller supplies the source list (root + worker_scope).
aura::orch::AgentScope* sources[] = {&root, &worker_scope};
aura::orch::CrossScopeFilter filter;
filter.alive_only = true;
filter.dedup_by_name = true;
auto snap = aura::orch::cross_scope_directory(sources, filter);
// snap.entries: [supervisor, worker-A, worker-B, peer-X] (or subset per filter)
// snap.entries[i].source_path = bp_scope_id() of the contributing scope ("as:3")
// snap.entries[i].source_seq  = index in `sources` (0 or 1)
// snap.scopes_visited         = sum across all sources (each walks descendants)
// snap.sources_count          = 2 (input span size)
// snap.entries_dropped        = filtered-out count (alive_only / name_prefix / dedup)
```

Rules (per Issue #3125):
1. **No** process-global registry. Caller owns the `span<AgentScope* const>`
   input — passing an empty span returns a snapshot with
   `sources_count = 0` and `entries.size() = 0`.
2. **Per-source `directory_snapshot({})` is called with an empty filter**
   (the cross-scope filter applies after merge). Each per-source call
   takes its own `ScopeEnterGuard` (`#2777`); concurrent caller +
   `~AgentScope` on the same source is detected.
3. **`source_path`** uses `AgentScope::bp_scope_id()` (`"as:1"`, `"as:2"`, ...)
   — the canonical session-local label introduced by `#3015`. Stable
   for the scope's lifetime; suitable for downstream dashboard
   grouping. Filter `source_scope_paths` matches against this same
   label (string compare, empty = include all sources).
4. **`dedup_by_name` defaults to `true`** (one row per name). An alive
   row replaces a reclaimed / spawn-failed / unknown row (#4096). Equal
   rank keeps the earlier source. Set `false` to keep duplicates
   (preserves cross-source fan-out for diagnostic dashboards).
5. **Not transactional** — best-effort at call time (matches
   `AgentDirectorySnapshot` `#2751` contract). Two callers racing on
   the same source scope observe independent snapshots.

Metrics (`query:orch-module-stats`, schema-3125):

| Key | Source |
|-----|--------|
| `cross-scope-directory-total` | per-call prim invocations |
| `cross-scope-directory-entries-total` | sum of `CrossScopeSnapshot::entries.size()` across calls |
| `cross-scope-directory-sources-total` | sum of input span size across calls (fan-out) |
| `schema-3125` / `issue-3125` | `kCrossScopeDirectoryIssue = 3125` |
| `cross-scope-directory-wired` | sentinel `1` (presence check) |

Regression: `tests/orch/test_agent_scope` (`ac3125_*`) +
`tests/orch/test_agent_name_table_isolation` (`ac3125_cross_scope_isolation`)
+ `tests/orch/test_orch_scope` (`ac3125_cross_scope_directory` — source-cite).

## Mailbox BP admission (default on, #2228 / #2535)

Production default: `kMailboxBpAdmitThresholdDefault = 32` — spawn with
`attach_mailbox` soft-rejects when `mailbox_bp_recent_total >= 32`.

Opt-out (legacy / diagnostic): `AURA_ORCH_BP_ADMIT_THRESHOLD=0`.
Quiet-period recovery: `#2398` / `AURA_ORCH_BP_WINDOW_MS` (default 30s).

### Per-spec override (Issue #2591, multi-tenant / multi-scope isolation)

Multi-tenant / multi-`AgentScope` hosts cannot rely on a single
process-wide threshold: one noisy producer scope can deny
`attach_mailbox` spawns for unrelated scopes/tenants. `#2591` adds a
**per-spec override** that isolates *policy* (not the gauge — the BP
recent gauge stays process-global for v1; cheaper, sufficient for
most production hosts).

`AgentSpec::bp_admit_threshold` is `std::optional<std::uint64_t>`:

| Value | Meaning |
|-------|---------|
| `nullopt` | Use process default (`#2535` default=32, or `AURA_ORCH_BP_ADMIT_THRESHOLD` env override) |
| `0` | **Admit off for THIS spawn** — always reject under `attach_mailbox` (cheap self-isolation for low-trust scopes) |
| `N > 0` | **Local threshold** — only deny if `mailbox_bp_recent_total >= N` (relax policy for trusted scopes) |

**Issue #2948 SSOT:** spawn admit and `watch_all` on_backpressure both call
`resolve_bp_threshold` / `load_mailbox_bp_recent`. Spec `0` = always-reject
this spawn; policy `bp_threshold=0` = process default (not always-reject).
Process env `AURA_ORCH_BP_ADMIT_THRESHOLD=0` = gate off (distinct from
spec-0).

Aura surface: `:bp-admit-threshold n` kwarg on `(orch:spawn-agent …)`:

```text
(orch:spawn-agent my-agent body :attach-mailbox #t
                   :bp-admit-threshold 64)  ; trusted scope, tolerate more BP
(orch:spawn-agent untrusted-agent body :attach-mailbox #t
                   :bp-admit-threshold 0)   ; always reject mailbox attach
```

Metrics: `spawn_bp_admit_reject_total` (process-default storm) and
`spawn_bp_admit_reject_override_total` (per-spec override storm —
separate counter so dashboards can distinguish "global BP storm"
from "local noisy producer").

Structured reject stays `quota_dimension="mailbox-bp"` + `reserved=0`
(no-leak contract `#2155`); reject path unchanged otherwise. Agent
frameworks can branch on `quota_dimension` to surface BP vs fiber /
memory quota in different ways. Scope-local recent BP counter is the
natural follow-up (heavier; v1 keeps process-global gauge +
per-spawn threshold only).

Regression: `tests/orch/test_per_scope_bp_admit`.

### Scope-local inherit (Issue #3015)

`bp_scope_id` is still opt-in on `spawn_agent_with_mailbox` / `orch:spawn-agent`.
Empty stays the **process bucket** (Soft / single-agent MVP / explicit `"-"`).

When spawning **through `AgentScope::spawn`** under production defaults
(`production_defaults_active` and `AURA_SANDBOX!=off`), an empty
`bp_scope_id` is filled with a session-local key (`as:<seq>`). Two
scopes no longer share `mailbox_bp_recent_total`, so a storm in A
cannot soft-reject B's `attach_mailbox` spawns. Soft / sandbox=off
does not inherit (zero extra atomic / no map lookup). Explicit
`bp_scope_id` is never overwritten. `"-"` (`kBpScopeProcessBucket`)
is the documented process-bucket opt-in.

Metrics: `spawn_bp_scope_inherited_total` (inherit applied) and
`spawn_bp_process_bucket_used_total` (production admit still on the
process gauge — operator fail-closed signal). No process-global
AgentRegistry; the key lives on the scope object only.

## Observability facade (Issue #2589)

Cancel-storm health for the **unified** hard-reclaim protocol
(`#2227` shared by `orch` + `parallel_orch`) is exposed through a
single `query:orch-module-stats` facade. No second primitive needed.

Source-of-truth split:

| Surface | Counters | Authoritative for |
|---------|----------|-------------------|
| `OrchModuleStats.join_drain_residual_total` / `_reclaim_total` / `_still_running` / `_body_retired_total` | `src/orch/agent_spawn.h` | `orch:agent-join` / `cancel_and_drain_*` paths (`#2397`) |
| `ParallelOrchStats.join_drain_residual_total` / `_reclaim_total` / `_join_drain_us_total` | `src/serve/parallel_orch.h` | `parallel_orch::parallel_run` Timeout path |

Facade keys (live read, **no double-bookkeeping**):

```text
query:orch-module-stats
├─ parallel-join-drain-residual-total            ← g_parallel_orch_stats.join_drain_residual_total
├─ parallel-join-drain-residual-reclaim-total    ← g_parallel_orch_stats.join_drain_residual_reclaim_total
├─ parallel-join-drain-us-total                  ← g_parallel_orch_stats.join_drain_us_total
├─ parallel-join-drain-source = 0                ← 0 = ParallelOrchStats (orch-side = 1; not wired to avoid mirror)
├─ orch-obs-facade-unified-2589 = 1              ← sentinel
├─ schema-2589 / issue-2589
├─ (orch-side) join-drain-residual-total / -reclaim-total / -still-running / -body-retired-total
│   ← OrchModuleStats (unchanged; orch paths bump directly)
```

**Dashboards / agents should query the facade**, not parallel_orch
internally. The facade is additive — `ParallelOrchStats` remains the
source of truth for parallel-only regression tests.

Issue #3733: the builder uses `query_hash_capacity_for` +
`insert_kv_checked` + `query_hash_finish` (same overflow contract as
`query:security-posture`). Probe miss stamps `hash-overflow=1` /
`overflow=1` instead of silently dropping tail sentinels. Additive
keys at the end of the insert list (old keys unchanged):
`spawn-tenant-required-total`, `spawn-bp-admit-reject-override-total`,
`join-reclaimed-deferred-cleanup-total`, `handoff-join-via-token-total`,
`handoff-join-via-token-timeout-total`, `reclaimed-dtor-under-account-total`,
`workflow-apply-total`. Soft/Off extra cost is one force-cap load.

Regression: `tests/orch/test_orch_obs_facade`.

## Security schedule gate (Issue #2590)

Pure gate that decides whether the orch / agent-body should **admit
new mutate**. Synthesizes:

- `commit_readiness().would_allow_commit` (Issue #2553, solve × linear
  × blame × truncate)
- Capability deny storm (#2534 short-window rate)
- `mid_fallback_rate_bp > SLO`
- Posture `wal_off` under Restricted (#2076)
- Production WAL append-fail SLO `would_arm_degraded` (Issue #3211 /
  #3056) — force_reason `wal-append-fail-breach`
- Mailbox under-boundary wait p99 / starvation throttle (Issue #2947 /
  #2903 / #2551) — default SLO 100 ms via
  `AURA_MAILBOX_UNDER_BOUNDARY_WAIT_SLO_US` (0 disables latency arm)

Production default denies new mutate when `would_allow_new_mutate=false`.
Soft / `sandbox=off` is **observe-only** (counters bump, never denies).
Mailbox already enqueued is **not** killed — gate is additive over
existing admission. #2587 mutate reject sites stay independent
defense-in-depth.

`src/orch/security_schedule_gate.h` provides:

| Symbol | Purpose |
|--------|---------|
| `enum class SecurityScheduleForceReason` | `ok` / `commit_not_ready` / `deny_storm` / `mid_fallback_slo` / `posture_degraded` / `mailbox_hold_slo` (#2947) / `wal_append_fail_breach` (#3211) |
| `struct SecurityScheduleInput` | knobs (commit_readiness_would_allow, *_hard_reject, capability_deny_storm, mid_fallback_slo_breach, posture_wal_off_restricted, mailbox_wait_p99_us, mailbox_starvation_throttled, mailbox_wait_slo_us, production_mode, soft_mode, wal_append_fail_would_arm) |
| `struct SecurityScheduleDecision` | `would_allow_new_mutate` + `force_reason` |
| `decide_security_schedule(in)` | **pure** — same input → same output, no atomics (#2590 AC1) |
| `evaluate_security_schedule(in)` | pure + bumps process-wide counters atomically (#2590 AC2 + AC3) |
| `g_orch_security_schedule_counters` | per-reason deny totals + last decision (`last_force_reason_code`, `last_would_allow`) |
| `reset_orch_security_schedule_counters_for_test()` | test reset |

Decision priority (first match wins, only when `production_mode && !soft_mode`):

| Condition | `force_reason` | allow |
|-----------|---------------|-------|
| `!commit_readiness_would_allow && commit_readiness_hard_reject` | `commit_not_ready` | false |
| `capability_deny_storm` | `deny_storm` | false |
| `mid_fallback_slo_breach` | `mid_fallback_slo` | false |
| `posture_wal_off_restricted` | `posture_degraded` | false |
| `wal_append_fail_would_arm` (#3211) | `wal-append-fail-breach` | false |
| `mailbox_wait_p99_us ≥ SLO` or `mailbox_starvation_throttled` (#2947) | `mailbox_hold_slo` | false |
| other | `ok` | true |

Query surface (`query:security-schedule-gate`, schema-2590 / schema-2947 / schema-3211):

```text
would-allow-new-mutate           ← last_would_allow (1=allow, 0=deny)
force-reason-code                ← last_force_reason_code (enum int)
checks-total / deny-total / allow-total
deny-commit-not-ready-total / deny-deny-storm-total /
  deny-mid-fallback-slo-total / deny-posture-degraded-total /
  deny-mailbox-hold-slo-total (#2947) /
  deny-wal-append-fail-breach-total (#3211)
wal-append-fail-breach / would-deny-admit (#3211)
security-schedule-gate-wired = 1
security-schedule-mailbox-hold-slo-wired = 1
security-schedule-wal-append-fail-wired = 1
schema-2590 / issue-2590
schema-2947 / issue-2947
schema-3211 / issue-3211
```

**Call sites** (caller wraps `evaluate_security_schedule()` BEFORE
admitting new mutate — additive):

- `orch:agent-body` mutate dispatch
- `orch:parallel-intend` mutate batch
- mutate-schedule entry points (typed_mutation_audit.h admission)

v1 ships the gate contract; orch admission wiring is per-call-site
(consumers wire via `evaluate_security_schedule` and surface the
deny via existing typed Aura errors). The #2543 AOT throttle pattern
(`decide_hot_update_throttle` in `aot_hot_update_health.hh`) is the
direct precedent.

Regression: `tests/orch/test_security_schedule_gate` (pure
idempotency + production/soft mode matrix + counter bumps + query
surface + README source-cite). No docs/design/ per #1655.

## JoinStatus contract (Issue #2661)

<!-- Language surface extension: Issue #2743 (status=reclaimed on Aura hash). -->

`Fiber::join` and `parallel_orch::parallel_run` return `serve::JoinResult`
with one of five statuses. The joiner MUST consult this table before
freeing any shared resource — Reclaimed is the one path where the body
may still be running under a non-yielding tight loop. Single post-join
cleanup protocol lives in `Evaluator::complete_agent_join_cleanup`
(`src/orch/agent_spawn.h`); orch `join_agent` / `join_agents` route
through it. The parallel Timeout residual path uses the same
`note_orphan_fiber` + Fiber dtor pair (no divergent cleanup).

### Aura language surface (Issue #2743)

`(orch:agent-join …)` and `(orch:scope-join-all …)` map
`JoinStatus::Reclaimed` → `status="reclaimed"` (hash field). Agents
**must** treat reclaimed as “body may still run; defer reservation /
mailbox / name-table free” — same contract as the C++ table below.
`(parallel-intend …)` exposes `join-status` (and `join-status-reclaimed`
when applicable) from the underlying `JoinResult` so residual-reclaimed
batches are distinguishable from ordinary `timeout` / `fail-fast`.
Metrics: `join_reclaimed_deferred_cleanup_total` remains authoritative;
additive `agent-join-reclaimed-total` counts Aura-side agent-join
reclaimed outcomes.

| `JoinStatus` | Body Done? | What joiner may free | Counter bumps |
|--------------|-----------|---------------------|----------------|
| `Ok` | yes | mailbox detach, reservation, name-table (via scope dtor) | `join_ok_total` (incremented after `complete_agent_join_cleanup`) |
| `Timeout` | no (drain in flight) | mailbox detach, reservation, name-table — after `cancel_and_drain_fiber` best-effort (`#2153` policy) | `join_fail_total` + `join_drain_residual_total` (if body still live) |
| `Cancelled` | no (drain in flight) | same as `Timeout` — after `cancel_and_drain_fiber` best-effort | `join_fail_total` + `join_drain_residual_total` |
| `Reclaimed` | **no** — force-reclaimed, body may still execute | **only** global-table drops: `Fiber::release_orphan_roots()` (mailbox attach pointer, EnvFrame slots). **NEVER** free body-stack owned objects. Defer reservation / mailbox / name-table until body exit / `~Fiber` pairs still-running gauge. | `join_reclaimed_deferred_cleanup_total` (new, #2661) — mirrors `#2498` orphan-roots counter so dashboards can distinguish "still draining" from "deferred". |

### Why Reclaimed is special (#2467)

A non-yielding tight loop body can hold the scheduler hostage. The
hard-reclaim path (#2227 / #2533) reclaims the Fiber so other agents
can make progress, but the body may still be running on a separate
worker (race window between mark_reclaimed and body exit). A naive
joiner would:
- free the arena reservation → under-count live work
- detach the mailbox → leave a dangling pointer on a published mailbox
  if the body still posts
- drop the name-table entry → leak if the body still references it

The `complete_agent_join_cleanup` helper splits this: global-table
drops are safe (mailbox attach pointer is now stale, dropping it does
not affect a still-publishing body — the body itself clears it on
exit). Body-stack owned objects stay held until `~Fiber` pairs the
still-running gauge.

### Counter reference (for dashboards)

| Surface | Counter | Bumped by |
|---------|---------|-----------|
| `OrchModuleStats.join_reclaimed_deferred_cleanup_total` | `src/orch/agent_spawn.h` | `Evaluator::complete_agent_join_cleanup` (Reclaimed path) |
| `Fiber::orphan_roots_dropped_on_reclaim_total` | `src/serve/fiber.cpp` | `Fiber::release_orphan_roots` |
| `Fiber::orphan_roots_hwm` | `src/serve/fiber.cpp` | `Fiber::release_orphan_roots` (CAS high-water mark) |
| `OrchModuleStats.join_drain_residual_total` / `_reclaim_total` | `src/orch/agent_spawn.h` | `cancel_and_drain_fiber(s)` |

Regression: `tests/orch/test_join_drain_reclaim` (extended per #2661
AC1-AC6). No docs/design/ per #1655.

## Kernel `orch:*` verbs and `std/orch` (#6254)

Before `(require "std/orch")`, the five kernel verbs (`K-ORCH-VERB-5006`)
are direct aliases of the fiber/channel primitives:
- `(orch:spawn thunk)` → `fiber:spawn` (returns integer fiber id)
- `(orch:send ch val)` → `channel:send`
- `(orch:recv ch)` → `channel:recv`
- `(orch:join fiber-id)` → `fiber:join`
- `(orch:cancel fiber-id)` → `fiber:cancel`

After `(require "std/orch")`, `std/orch` preserves the exact kernel contract
for procedure/integer arguments (forwarding to `fiber:*` / `channel:*`) while
adding named-agent dispatch for string names and agent handle hashes
(`(orch:spawn name handler)`, `(orch:spawn name)`, `(orch:send name val)`,
`(orch:recv name)`, `(orch:join name)`, `(orch:cancel name)`). Invalid
`orch:spawn` argument shapes raise an explicit error instead of silently
returning `#f`.

## Region concurrency prerequisites and report fields (#6256)

`orch:scope-join-all` and `parallel-intend` distinguish key-based eligibility
from actual runtime concurrency:
- `isolation-level`: key-based eligibility from `decide_isolation`
  (`"region-concurrent"` when ≥2 distinct non-zero `:region-key` values were
  supplied for the batch, else `"serialized"`).
- `effective-isolation-level`: actual runtime execution isolation —
  `"region-concurrent"` **only** when all four prerequisites hold:
  1. ≥2 distinct non-zero `:region-key` values for the batch,
  2. production defaults active (default / `--preset dev` / `ci` / `prod`;
     `AURA_SANDBOX=off` stays serialized),
  3. workspace region concurrency enabled,
  4. `AURA_WORKSPACE_CONCURRENT_MUTATION_POLICY=scoped-parallel` (default
     policy is `single-writer`, which serializes bodies on `eval_mu`).
- `eval-serialized`: `#f` iff `effective-isolation-level` is
  `"region-concurrent"` (or `"best-effort-pure"` under `parallel-intend :pure #t`).
