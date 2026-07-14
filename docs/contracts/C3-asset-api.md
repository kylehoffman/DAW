# C3 — Asset API Contract

**Version:** 1.0.0 (draft, frozen at G0)
**Boundary:** client asset transfer manager ↔ sync server asset store.
PLAN.md §2.2–§2.3, §5.2–§5.3. **Companion:**
[C1](C1-engine-snapshot.md) (snapshots reference assets by handle),
[C2](C2-op-wire-schema.md) (ops carry `assetRef`s, never asset bytes).

## Model: content-addressed blob store

- **Address = BLAKE3 hash of content.** Identical bytes → one address →
  synced once (dedupe). An `assetRef` in the CRDT doc is just this hash
  plus metadata; **bytes never travel in the op stream.**
- **Immutable.** An address always denotes the same bytes. "New version of
  a plugin blob" = new content = new address; the PluginSlot's
  `stateBlob.assetRef` is repointed via an op (§5.2 version counter + LWW).
- **Chunked + resumable.** Large recordings and stems upload/download in
  fixed chunks; interrupted transfers resume (P3 exit criterion: survive a
  client restart mid-transfer).

## Asset kinds

| Kind | Producer | Consumer | Notes |
|---|---|---|---|
| recorded take | recording client | all peers | placeholder clip until it lands (§4.3) |
| rendered stem | plugin-owner client | non-owner peers | §5.3 freeze/substitution; persists so peers hear it offline |
| plugin state blob | plugin-editor client | all peers | ~7.4 KB for Archetype (P0-E) — tiny, but same path |
| sample / imported file | importing client | all peers | — |

## Operations

```
PUT   /asset            body: bytes            -> { hash, size }          # small blobs (e.g. plugin state)
POST  /asset/init       { size, hash? }        -> { uploadId, chunkSize, have: [chunkIndex] }
PUT   /asset/{uploadId}/chunk/{i}   body: bytes -> { received: [i] }
POST  /asset/{uploadId}/complete    { hash }   -> { hash, size } | 409 hashMismatch
GET   /asset/{hash}                            -> bytes  (206 range supported, resumable)
HEAD  /asset/{hash}                            -> 200 (exists) | 404   # dedupe pre-check
GET   /asset/{hash}/meta                       -> { size, kind, refcount? }
```

- **Upload flow:** client BLAKE3-hashes locally → `HEAD` (skip if exists,
  the dedupe win) → `init` → send only missing chunks (`have` enables
  resume) → `complete`; server **verifies the hash** before accepting
  (`409` on mismatch — guards corruption and lying clients).
- **Download flow:** resolve `assetRef.hash` from the doc → `HEAD`/`GET`
  with range; the transfer manager feeds bytes into the message-thread
  sample cache that C1 hands the RT thread as a stable handle.

## Client-side transfer manager responsibilities

- Background up/download off the RT and message threads (worker pool).
- Placeholder lifecycle: emit "recording…/syncing…" clip state to the UI;
  flip to playable when bytes land and the sample cache handle is ready.
- Retry/backoff, resume-on-reconnect, integrity re-check on completion.
- Local cache keyed by hash so re-opens don't re-download.

## Lifecycle & GC

- Assets are **referenced from the CRDT doc + version history**. The
  server MAY refcount/GC only assets unreachable from any live doc or
  retained snapshot. Stems for a still-referenced slot are retained even
  when the owner is offline (§5.3 — peers must keep hearing them).
- Version history pins the asset generations it snapshots (§7.2).

## Invariants

1. Address is exactly BLAKE3(content); server rejects mismatches.
2. Bytes are immutable per address; no in-place mutation.
3. Op stream carries refs, never asset bytes.
4. A completed asset is fully durable before any op references it becomes
   authoritative for playback (no dangling refs to half-uploaded assets).

## Change policy

New asset kinds or optional metadata fields bump minor. Changing the hash
function, the chunk protocol, or invariants 1–4 bumps major (asset-store
and client owners re-review). Migration for a hash-function change is a
re-address pass, not an in-place edit.
