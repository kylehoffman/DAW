# C2 — Op / Wire Schema Contract

**Version:** 1.2.0

> **1.2.0 (U5, MIDI):** track `type` extends to `instrument` (chain slot 0
> is the instrument; renders like an audio source in the topo order). A
> clip MAY carry a `midi` map (noteId → { pitch, start, length, vel } —
> numbers, times in samples relative to the clip start); such clips have
> `assetRef: null` and are windowed to the clip extent at compile time.
> Note edits are LWW per field; note add/remove ship plain-data selective
> inverses like clips. Undo-of-delete of a peer-overwritten note follows
> the same skip-and-surface rule as every structural op.

> **1.1.0 (U4):** schema additions (minor per the change policy): track
> `type` extends to `bus` | `return`; new track-level LWW fields `output`
> (`""`/absent = master, else a bus track id) and `sends`
> (Y.Map: returnId → { level: dB, pre: bool }). Ordering stays fractional-
> index. Invalid routing (self-loops, unknown or backward targets) is
> resolved client-side at compile time by falling back to master — the doc
> may briefly hold routing that a compiler refuses, which is convergent and
> harmless. Send alignment under PDC is exact when senders' main outputs
> share a summing depth; mixed-depth sends may misalign by the depth
> difference (v1 limitation, revisit with per-edge send delays).
**Boundary:** client ↔ sync server (CRDT ops, presence, locks). PLAN.md
§2.2–§2.3, §3. **Companion:** [C1](C1-engine-snapshot.md) (what the synced
model compiles into), [C3](C3-asset-api.md) (assets referenced by ops).

## Decisions locked by P0-S

- **CRDT library: Yjs.** Doc = the §2.4 project tree. Ops on the wire are
  **opaque Yjs binary updates**; the server relays and logs them without
  parsing CRDT internals.
- **Ordering is never a Y.Array move.** Tracks, clips, and plugin slots
  live in `Y.Map` keyed by StableId with a **fractional-index `ord`**
  field; concurrent reorders converge with no duplication. (P0-S scenario
  3 reproduced the Y.Array duplication failure and the fractional-index
  fix.) Ties broken by id; background rebalance op if indices deepen.
- **Every mutation carries an author.** Local transactions use origin
  `user:<userId>`; this drives per-user undo (P0-S confirmed
  `Y.UndoManager` + `trackedOrigins` gives Google-Docs undo natively) and
  presence attribution.

## Three channels, one socket

| Channel | Durability | Payload |
|---|---|---|
| **ops** | durable op log (late join, offline catch-up) | opaque Yjs update + envelope |
| **presence** | ephemeral, never persisted | cursors, playhead, selection, monitoring/recording badges |
| **locks** | server-authoritative lease state | acquire/renew/release/deny |

## Envelope (framing around every message)

```
Envelope {
  v:        u16            // protocol version
  channel:  ops | presence | lock
  projectId: StableId
  userId:   StableId       // authenticated server-side; client claim is advisory
  seq:      u64            // per-connection monotonic (dedupe/ordering)
  body:     <channel-specific>
}
```
Transport: WebSocket now; binary framing (protobuf/flatbuffers envelope
wrapping the opaque Yjs bytes), WebTransport later (PLAN.md §10). The Yjs
update inside `ops.body` is not re-encoded — it passes through.

## ops channel

```
OpBody {
  update:   bytes          // opaque Yjs update (Y.encodeStateAsUpdate delta)
  origin:   "user:<id>"    // author tag, mirrored for server-side attribution
}
```
- **Late join / catch-up:** client sends its state vector; server replies
  with the missing delta from the durable log (P0-S: full 32-track state
  ~97 KB, so even worst-case catch-up is small).
- **Offline:** client edits its local replica; on reconnect, state-vector
  reconciliation exchanges deltas both ways (P0-S scenario 4). Edits to
  **lockable** objects made offline are staged, not free-applied — see
  lock channel + PLAN.md §2.2.
- Server persists updates verbatim; it MAY periodically compact the log to
  a snapshot + tail (does not change client semantics).

## presence channel

Ephemeral pub/sub, dropped on disconnect, never in the op log.
```
PresenceBody {
  cursor:    { trackId, tick }?
  selection: [StableId]?
  playhead:  tick?
  flags:     { monitoring: bool, recording: bool }   // §4.4 badges (state itself stays local)
  color:     assigned by server at join
}
```

## lock channel (server-authoritative lease, §3.1)

```
LockRequest  { action: acquire | renew | release, objectId: StableId, objectKind: clip | pluginSlot }
LockGrant    { objectId, holder: userId, expiresAt: serverTime }   // 60s TTL, heartbeat-renewed
LockDenied   { objectId, holder: userId }                          // -> non-blocking toast, never modal
LockReleased { objectId }                                          // explicit release or expiry
```
- Acquire is **implicit on edit-gesture start** (clip-edge mousedown,
  plugin-editor open); release on gesture end or **1-minute inactivity
  expiry**. Server is the single authority — no lock state in the CRDT.
- Locks restrict **writing only**; everyone always views live state.

## Undo contract (per-user, §7.3)

- Field/param edits: covered by `Y.UndoManager` scoped to the local
  origin. No custom inverses needed (P0-S proven). Undo of a field a peer
  has since overwritten is a safe no-op.
- **Structural ops (delete-clip, split, join) MUST NOT rely on
  UndoManager.** P0-S scenario 10/10b proved undo-of-delete **loses any
  key a peer concurrently overwrote inside the deleted subtree — with
  `gc:true` and `gc:false` alike** (the peer's newer item lives in the
  deleted subtree; undo only resurrects its own delete's items). Locks
  prevent the live-concurrent case, but offline staging can reproduce it.
  Therefore **every structural op type ships a defined selective inverse
  that captures a plain-data snapshot at op time, plus a replay-test
  case** — enforced from P2 (DEVELOPMENT §6). This contract is where new
  op types register that inverse.

## Change policy

Adding a channel message type or optional envelope field bumps minor.
Changing framing, the author-tag convention, or lock semantics bumps major
(both client and server owners re-review). A replay corpus of recorded op
traces is the compatibility gate (DEVELOPMENT §6).
