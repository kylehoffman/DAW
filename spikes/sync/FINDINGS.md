# P0-S Sync Spike — Findings

Headless Yjs prototype of the PLAN.md §2.4 schema. Two-to-three simulated
clients over a fake relay with controllable partitions ([harness.js](src/harness.js)),
schema mapping in [schema.js](src/schema.js), scenarios in
[scenarios.js](src/scenarios.js). Run with `node src/scenarios.js` —
26 checks, all passing (including the G0-audit scenarios 8–10b below).

## Verdict

**Yjs is fit for purpose. Recommend closing the G0 CRDT decision as Yjs**
— no cracks found that would justify evaluating Automerge (the plan's
trigger condition for doing so). Op sizes, merge behavior, offline
reconciliation, and per-user undo all behave as the design requires.

## What was verified

1. **Field-level merge** (§2.3): concurrent edits to different fields and
   different clips merge losslessly; same-field conflict resolves to a
   single winner on all replicas (LWW at Yjs's map-key granularity). In
   product, per-clip locks prevent same-field races anyway.
2. **Offline → reconnect** (§2.2): state-vector reconciliation merges
   offline edits with everything missed; replicas hash-identical after.
3. **Per-user undo works natively** (§7.3): `Y.UndoManager` with
   `trackedOrigins` scoped to the local user's origin tag gives exactly
   Google-Docs-style undo — A's undo steps over B's interleaved edits and
   reverts only A's, with redo, converging on all replicas. **This
   de-risks the biggest §7.3 unknown: no custom inverse-op engine is
   needed for map/field edits.**
4. **Undo vs later overwrite is safe by default**: undoing an edit that a
   peer has since overwritten is a **no-op** — the peer's newer value
   survives. Product needs only a "nothing to undo" surface, not conflict
   resolution.
5. **G0 audit additions (scenarios 8–10b):**
   - **Equal-`ord` tie**: two clients concurrently inserting "between the
     same neighbors" compute identical fractional indices; the id tiebreak
     (now implemented in `ordered()`) yields identical display order on
     all replicas. Without it, replicas silently disagree on order.
   - **True late joiner**: a third client joining after history exists
     converges from state-vector catch-up alone and can edit immediately.
   - **Structural undo limit — the one real UndoManager gap.** A deletes
     a clip while B concurrently edits a field inside it; A undoes the
     delete. The clip returns with its pre-delete content **except the
     concurrently-edited key, which is lost entirely — with `gc:true` AND
     `gc:false`**. GC is not the cause: B's write created a newer item
     inside the deleted subtree, and undo only resurrects items removed
     by its own tracked delete. **Consequence (binding on P2/C2):
     structural delete ops must ship an explicit inverse that captures a
     plain-data snapshot at delete time**; UndoManager alone is only
     sufficient for field-level edits. Per-clip locks prevent the
     concurrent half of this scenario in normal operation, but offline
     staging can still produce it.

## Measured (M2 MacBook-class, Node 26, Yjs 13)

| Metric | Result |
|---|---|
| Build 32 tracks / 512 clips / 32 plugin slots | ~103 KB of updates total |
| Param burst, 10,000 sets on one param | 61 ms end-to-end, ~37 B/op |
| Late-joiner full state after all of the above | ~97 KB |

A busy human session is orders of magnitude below 10k ops/61 ms, and
late-join state stays trivially small. Confirms §2.3's headroom claim.

## Design consequences (feed into contracts C1/C2)

1. **Do not use Y.Array for track/clip/chain ordering.** Array "move" is
   delete+reinsert; two concurrent moves of the same element **duplicate
   it** (reproduced in scenario 3a: `[t2, t1, t3, t1]`). Instead: entities
   live in a `Y.Map` keyed by id, with a **fractional-index `ord` field**
   for ordering (scenario 3b — converges, no duplicates). Same-`ord`
   ties broken by id. Periodic rebalance if indices get pathologically
   deep — a background housekeeping op.
2. **Author tagging = transaction origins.** Every local transaction is
   made with origin `user:<id>`; this is what UndoManager selects on, and
   it doubles as the attribution stream for presence UI. The op schema
   (C2) must carry the origin.
3. **Param automation-write floods are cheap** (~37 B/op) but 10k ops for
   one knob gesture is silly on the wire — coalesce continuous param
   gestures client-side (e.g. 30–60 Hz sampling while gesturing, final
   value on release). Automation *lanes* store points; live param sync
   doesn't need every mouse-move.
4. **Plugin blobs stay outside the CRDT** as designed (§5.2): the doc
   holds only `{version, assetRef}`; the harness confirmed nested-map LWW
   is sane for the version-counter pattern.

## Not covered here (lands in later phases by design)

- Real transport (y-websocket vs custom protobuf relay) — P1
- Lock service — P2 (locks are server-authoritative, not CRDT)
- ~~Undo for *structural* ops beyond field edits~~ — now covered by
  scenario 10/10b above: explicit inverses required, rule confirmed
- Subdocument-per-track partitioning — only needed if doc size becomes a
  problem; 97 KB says it won't for a long time
