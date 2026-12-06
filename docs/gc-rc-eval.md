# Reference Counting and Remembered Sets: Evaluation (Issue #5741)

#5741 has three parts, and only one of them is a default-on change:

| Part | Outcome in this issue |
|---|---|
| Persistent (structural-sharing) `hash` / `vector` | **Shipped.** `immutable-hash` / `ihash-*` (landed in #4638) and the new `immutable-vector` / `ivector-*`; mutable versions unchanged, the new surface is opt-in. |
| Card-table remembered set for cross-generation references | **Deferred.** #5741 itself gates it on #5744's non-moving generational prototype being *accepted*, which it is not: #5744 only measured. Nothing here commits Aura to a remembered set, and the card-scan acceptance clause is cancelled until that prototype exists. |
| Reference counting for explicitly shared mutable objects | **Evaluated, not implemented.** The sections below are the report the issue asks for: data, expected benefit, complexity, decision. |

## Why structural sharing comes first

The #5732 shape (parse a JSON state, rebuild a 60-key state hash every tick)
pays twice: it re-allocates the whole map, and both the old and the new map
stay live until the next cycle. Structural sharing removes the rebuild — a
write allocates the path nodes only — and, because the untouched subtrees are
shared, the old version and the new version do not double the live set.

Measured on this box (arm64, one run per row,
`tests/bench/imm_shared_state.aura`, 60 keys x 300 ticks):

| Path | Allocated per tick | Total | Incremental GC cycles in window |
|---|---|---|---|
| rebuild a fresh hash | 6,069 B | 1,820,840 B | 526 |
| carry the map, `ihash-set` only the key that changed | 528 B | 158,278 B | 9 |
| carry the map, `ihash-set` all 60 keys (worst case) | 34,361 B | 10,308,185 B | (not gated) |

So the target shape — one field changes per tick — allocates **9% of the
rebuild path** and triggers **9 GC cycles instead of 526**. The third row is
the honest counter-example: when every entry changes, structural sharing is
*5.7x worse* than rebuilding, because each write copies its path nodes and the
arena keeps them. Structural sharing is a win for delta updates, not for
whole-state rewrites.

Single-key update on a big map (fixnum keys, one `ihash-set` after the build):

| Map size | Bytes allocated by the update |
|---|---|
| 1,000 keys | 464 B |
| 1,000,000 keys | 844 B |

Allocation follows the trie depth (`log32 n`: 2 levels vs 4), not the key
count — which is what the AC allows ("only the path depth").

The gate is `tests/bench/imm_shared_state.py`: it runs both paths and fails if
the persistent path does not allocate at most half of the rebuild path, and if
a single-key update on a 1,000,000-key map allocates more than 3x the same
update on a 1,000-key map (one extra trie level is expected; scaling with the
key count is not).

Two honest caveats:

- The persistent nodes live in a **native** arena, not on the tracing heap.
  `query:gc-pause-stats` exposes `gc-immutable-hash-arena-bytes` and
  `gc-immutable-vector-arena-bytes` so the cost is countable next to the GC
  numbers; the gate adds those bytes to the persistent path's bill.
- The arenas are **append-only**: every write adds path nodes and nothing is
  reclaimed, so a workload that rewrites a map retains every version's nodes
  until process exit. Building the 1,000,000-key map (1,000,000 writes) peaks at
  ~960 MB RSS — roughly 1 KB per write — while the live map is a fraction of
  that. Reclaiming superseded nodes needs either a version-aware sweep or a
  reference count, which is exactly the RC question evaluated later in this
  note; until then the persistent surface is for bounded, opt-in use.
- The arenas are **not traced by the collector**. A value that is reachable
  only through a persistent structure is safe today only for the families the
  root flush marks wholesale — `pairs_` and `string_heap_` are all-roots
  (`Evaluator::flush_gc_roots`), while `vector_heap_` is swept. So a
  persistent map holding lists is safe; a persistent map holding a *vector*
  can dangle. Before the persistent surface is promoted past "opt-in
  evaluation", the arenas have to join the root set (or the collector has to
  trace through them). That is a follow-up, not something this issue hides.

## Card-table remembered set (deferred)

The design in #5741 is a card table (e.g. 512-byte cards) whose write barrier
only sets a bit, merged into the single flag word #5736 already maintains, with
immutable objects producing no cards (they are never written after creation).

It is deferred for a sequencing reason: a remembered set is only cheaper than a
full mark if a minor cycle exists to consume it, and #5744 explicitly declined
to build the minor cycle without knowing this cost. #5744 measured that 91-99%
of live pairs at a cycle under S1/W3 are old, which is the *necessary*
condition for a minor cycle; it is not a measurement of card scanning. The
right order is: accept the #5744 prototype, then measure

- card dirty rate for the S1/W3 loads,
- remembered-set scan time at 2,000,000 old objects with 1% updated (the
  #5741 target: < 1 ms),
- bytes promoted by the barrier,

and only then decide. Per the issue text, if #5744's prototype is not adopted,
the card-scan acceptance clause is cancelled rather than satisfied by a
half-built table. None of the three metrics is emitted today; when the
prototype lands they belong in #5720's registry, not in a private counter.

## Reference counting: report

The proposal is limited by design: biased reference counting for a small set
of explicitly shared mutable objects (channels, the global hash), cycles still
reclaimed by tracing. Three mechanisms were evaluated.

### 1. Owner-biased counts (non-atomic for the creating fiber, atomic for the rest)

- **Benefit.** "Last reference gone" becomes immediate, so a channel or global
  map that a fiber drops is reclaimed at the drop instead of waiting for the
  next cycle. For objects that are *not* shared with any other fiber the count
  never leaves the owner's thread, so the increment is a plain add.
- **Cost.** Every object needs a count word (or a count table indexed by slot).
  For a pair (car/cdr = 16 bytes) that is +50% heap; for vectors/closures it is
  smaller relative overhead but still non-zero. Every store that moves a
  reference must decrement + possibly release recursively, which is a second
  barrier next to #5736's write barrier — and the barrier is on the hot path of
  every `set!` / `vector-set!` / `hash-set!`. The "shared bit" branch means
  every decrement tests whether the count is atomic.
- **Interaction with #5715.** The collector is non-moving, so an object's
  identity is stable, which removes the classic RC/moving-collector hazard. But
  the collector already reclaims acyclic garbage in the nursery, so early
  reclamation only pays for objects that survive long enough to be promoted —
  and those are precisely the "shared" objects where the count is atomic.

### 2. Frozen subgraphs (one SCC count per `fiber:send` / `fiber:spawn` payload)

- **Benefit.** A deep immutable payload handed to another fiber is counted
  once per strongly-connected component instead of once per node, so the send
  itself does not walk and bump every cell. The receiving side frees the whole
  component at once.
- **Cost.** The sender has to compute SCCs (Tarjan, or a depth-first pass with
  a bounded budget) on every send. #4714's copy-on-send and #5714's promotion
  path already walk the payload, so the SCC pass could ride that walk — this is
  the most attractive of the three mechanisms, but it needs the payload walk to
  be authoritative first: #4715's incremental overlay still lacks implicit
  interception, so "the payload is exactly this graph" is not yet a fact the
  engine can rely on.

### 3. "Unique then update in place" for private data

- **Benefit.** A count of 1 lets `hash-set!` / `vector-set!` mutate in place,
  which restores the mutable-hash constant factor for the overwhelmingly common
  private case and avoids allocating a path node at all.
- **Cost.** The count of 1 must be *provable*, not observed: a fiber that holds
  one reference but handed the value to a channel earlier (or stored it in a
  closure still reachable from another fiber) would corrupt the shared copy.
  That pushes the whole ownership analysis into the type/runtime layer, and the
  failure mode is silent aliasing.

### Data and verdict

The data available today argues against implementing RC now:

- #5743/#5744 live-set shapes show the heap is dominated by long-lived,
  promoted pairs (99% / 91% / 99% of live pairs are old at steady state). RC
  does not remove those — they are reachable by definition — it only removes
  them *earlier* when the last reference drops.
- The garbage RC would collect ahead of the collector is the part the
  incremental collector already reclaims cheaply: young, acyclic, unreachable
  from roots.
- The cost is paid on the hot path (a count word per object and a decrement in
  every store), which is exactly where #5736's barrier budget is already
  tight.

**Decision: do not implement RC now.** Revisit when there is a measured
"single-handle death" signal: a counter of live objects whose only strong
reference is one that a fiber is about to drop (channels and the global hash
are the candidates). Adding that counter to the #5720 registry is the concrete
next step if this direction is picked up; until then any RC work would be
optimizing a benefit nobody has quantified.

## Follow-ups this issue leaves open

1. Trace the persistent arenas (or pin their values) before promoting
   `immutable-*` past opt-in — see the caveat above.
2. Card dirty rate / remembered-set scan time / promoted bytes once the #5744
   prototype is accepted; the card-scan clause stays cancelled until then.
3. A "single-handle death" counter if the RC direction is revisited.
4. Persistent vector read cost: pointer chasing trades read latency for update
   allocation. The bench prints wall time for both paths; the gate only asserts
   allocation, because on this box the 60-key read is within noise. Larger
   vectors should be measured before the surface is recommended over flat
   vectors for read-heavy code.
5. AOT-C has no native persistent-vector trie (`--emit-c` refuses
   `immutable-vector` / `ivector-*` with a located error), so the persistent
   vector is interpreter/IR-only for now. The persistent hash *is* native in
   `lib/rt/prim.c`; this issue also taught its `equal?` to compare immutable
   hashes by content, which is what made the three-way fixture agree. Giving the
   C runtime the same trie is the follow-up that removes the refusal.
