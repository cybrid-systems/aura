# RFC: Agent-paradigm security model (v0.3.18)

Status: design baseline for v0.3.18 (#6237). This RFC fixes the scenarios,
subject model and acceptance contract for the v0.3.18 issues (#6238–#6252).
It does not change runtime behavior.

## Scope

Aura already has four separate layers:

| layer | question | authority |
| --- | --- | --- |
| authorization | what may this principal do? | capability effects, presets, grants |
| sandbox strength | how strictly are checks applied? | `restricted` / `strict` / `off` |
| tenant isolation | who is separated from whom? | tenant roots, filesystem roots, cross-tenant fences |
| provenance | what happened, why, and who did it? | security audit, mutation log, worldline |

v0.3.18 adds the agent paradigm on top of those layers. A single process and
tenant can run several agents and sub-agents; model-generated code and tool
results are untrusted; and the real `std/agent` commit path is
`mutate:atomic-batch`, not one `mutate:rebind`.

The new concepts are:

- **agent principal** — a tenant-scoped subject finer than the process/tenant.
- **delegation attenuation** — a child agent gets only a subset of its
  parent's currently effective capabilities, with expiry and revocation.
- **proposal/commit split** — proposing an operation never changes the live
  workspace; committing re-checks every operation with the same per-operation
  authorization as a direct call.

No parallel capability namespace is introduced. Operation names, presets and
grants keep their existing meanings.

## Scenarios and acceptance contract

### S1. Single-agent loop

observe → propose → check → apply (`mutate:atomic-batch`) → verify → record.

- A production narrow grant `--preset prod --grant mutate:rebind` must cover
  this real commit path: every sub-operation in the batch is authorized by
  its own operation name (#6238).
- A failed batch must restore both topology and every definition's value, or
  report an explicit failure instead of claiming restoration (#6239).
- A bare primitive success remains an honest ungated `KEEP`; gate-accepted
  commits record the gate name and reason, so agents can distinguish primitive
  success from accepted evidence (#6270).

### S2. Model-generated code

Code loaded by `llm-ask` / `safe-eval` / `set-code` is untrusted. It never
inherits all capabilities of the agent that generated it; commit-time checks
still use the caller's effective capabilities and the operation name.
Prompt text and tool results cannot grant capabilities or choose an
out-of-scope target.

### S3. Prompt and tool-result injection

Retrieved content, user input and web text are data, not authority. They
cannot change the current agent's grants, widen a delegation, or redirect a
commit to another agent's target.

### S4. Multi-agent orchestration

`std/orch` runs multiple agent fibers in one process. An agent's effective
capabilities are:

    process grant ∩ tenant grant ∩ agent grant

The agent layer can only narrow. A sibling agent cannot use another agent's
grant through messages, shared workspace or `mutate:rebind`. If no separate
agent grant is set, behavior stays equal to the existing tenant grants. Hot
paths add no virtual dispatch.

### S5. Sub-agent delegation

A parent delegates to a child:

- requested capabilities are intersected with the parent's current effective
  capabilities; excess is dropped, never elevated;
- delegation has an optional deadline and use-count limit;
- parent or host can revoke it; expiry/revocation denies later operations;
- a batch already started re-checks delegation before commit;
- a child cannot re-widen and pass capabilities to another child;
- delegation, expiry and revocation are audited.

### S6. Colony / swarm search

Concurrent trials run in isolated shadow workspaces or overlays. A failed
trial is discarded without changing live topology or definition values.
Concurrent trials do not see each other's uncommitted changes. A successful
commit still goes through per-operation authorization. Colony reasons remain
attached to each change.

### S7. Tool calls

- Network authorization may be narrowed by host/address range; unlisted
  destinations are denied.
- Exec stays denied by default in production; an explicit grant narrows to
  listed commands.
- An untrusted agent cannot load native code by default. When the host grants
  FFI, the audit records the agent, library name and that native code runs
  outside the Aura sandbox.
- Tool return values never elevate the caller's authority.

### S8. Secrets

`std/secret` values cannot be read as plaintext by an agent: `secret-read`
and `secret:use-raw` are denied under an agent layer, and `secret:use` passes
a scoped opaque handle (never raw plaintext) consumed by trusted native
transports (`http-request`, `http-post`) and revoked on return. Security
audit, provenance and errors never contain secret contents. Secret directories
are not exposed by default read scope. Secret writes/imports still require the
original admin grants.

### S9. Approval

High-risk operations (changing a function body, restoring the whole
workspace, loading native code, widening grants) require host or `std/gate`
approval in production. Approval is bound to the operation, target and agent;
it cannot be reused for another target or agent, expires or can be revoked,
and does not widen `mutate:rebind` to other operations.

### S10. Shadow / canary trials

Validation runs in a shadow workspace/overlay. Failed validation leaves live
unchanged; a successful result commits through per-operation authorization.
Concurrent trials have isolated visibility.

### S11. Runtime revocation

Revoking a grant or delegation always blocks subsequent operations. A batch
that has not committed re-checks authority at commit time. Replaying a
provenance record never re-grants a capability that no longer exists.

### S12. Runaway loops and budgets

Change count, failed retries and resource quotas are limited per agent.
Exceeding the budget returns a structured denial and leaves live unchanged,
with no half-batch. This reuses the existing rebind radius/budget gates rather
than defining a contradictory budget. Tenant isolation rules are unchanged;
the agent subject is a stricter layer inside the tenant.

### S13. Post-incident accountability

Every allowed or denied change records agent principal, parent agent, round,
reason, operation name and the grant used, and supports querying by agent or
round with before/after definitions. Prompt text is not stored in full; a
hash may correlate it. Worldline, mutation log and security audit expose one
correlatable change id; `macro-self-evo-not-granted` probes do not drown the
change's audit conclusion; a budget rejection produces one complete
`ROLLBACK` with cone/budget/radius and old/new values; lineage/candidate
records carry agent/parent/round provenance without changing old logs.

### S14. Embedded hosts and package skills

Each embedded session has its own preset. The session itself is not a sandbox;
the host's process/tenant settings still bound what the session can do.
Third-party skill/package capabilities remain the intersection of declaration
and grant.

### S15. Production sandbox integrity

Production preset and the default Restricted mode ignore/reject
`AURA_SANDBOX=off` and say checks remain active; dev keeps the local
debugging hatch. Production read access is scoped to the project/tenant root
with `read:DIR/` symmetric scopes, rejecting `..` and escaping symlinks.
Production macro hygiene rejects stale macro-introduced stable references
with `hygiene-stale` instead of silently refreshing them.

## Design principles

1. Keep authorization, check strength, tenant isolation and provenance as four
   layers. Extend subjects and delegation; do not rebuild the stack.
2. No parallel capability system. Batch sub-operations are authorized by the
   sub-operation's own name. Narrow `mutate:rebind` never admits
   `mutate:set-body` just because both appear in a batch.
3. Express invariants in C++26 contracts/concepts and static checks where
   possible; do not add virtual calls to hot paths.
4. Native code admitted by FFI is outside the Aura sandbox; record that fact
   in audit. Untrusted agents cannot enable it by default.
5. Rejections are structured and auditable; failed operations never
   half-commit and never report restoration unless verified.

## Current reproduced gaps

| issue | gap |
| --- | --- |
| #6238 | prod `--grant mutate:rebind` is bypassed by `mutate:set-body` inside `mutate:atomic-batch` |
| #6239 | failed `mutate:atomic-batch` reports topology restored but function values stay changed |
| #6240 | prod default read can read arbitrary host files; no read path scope |
| #6241 | `AURA_SANDBOX=off` still disables all checks under production/restricted |
| #6242 | prod auto-refreshes stale macro-introduced stable refs instead of `hygiene-stale` |

## Relationship to presets and grants

- `--preset dev`: local self-evolution; `write`/`mutate`/`read` available,
  `AURA_SANDBOX=off` remains a dev debugging hatch, automatic refresh allowed.
- `--preset ci`: dev-like behavior with writes constrained to `out/`.
- `--preset prod` (also the default Restricted): readable within the
  project/tenant root; `write`, `exec` and `mutate` denied; accepts narrow
  grants `mutate:rebind`, `network`/`net`, `ffi`, plus scoped forms such as
  `read:DIR/` and target-narrowed tool grants introduced by v0.3.18.
- Agent and delegation grants always intersect with process and tenant grants;
  they never widen them.

## Issue mapping

- W0: #6237 (this RFC).
- W1 bugs: #6238, #6239, #6240, #6241, #6242.
- W2 subjects/delegation: #6243, #6244.
- W3 proposal/approval/shadow: #6245, #6246, #6247.
- W4 tools/native/secrets: #6248, #6249.
- W5 provenance/budgets/audit: #6250, #6251, #6267, #6268, #6269, #6270, #6271.
- W6 acceptance/docs/gates: #6252.

## Non-goals

- No new parallel capability names or a second grant table.
- No cloud KMS or external IAM.
- No remote cross-machine agent transport.
- No automatic release from this milestone.
