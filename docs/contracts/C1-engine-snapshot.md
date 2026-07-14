# C1 — Engine Snapshot Contract

**Version:** 1.0.0 (draft, frozen at G0)
**Boundary:** state/sync layer (producer, message thread) → RT audio engine
(consumer, audio callback). See PLAN.md §2.1, DEVELOPMENT.md §6.
**Companion:** [C2](C2-op-wire-schema.md) (what mutates the model that
compiles into snapshots), [C3](C3-asset-api.md) (assets a snapshot references).

## Purpose

The snapshot is the **only** thing the RT thread reads. The state layer
compiles the mutable project model into an immutable, fully-flattened
playback graph and publishes it by **atomic pointer swap**. The RT thread
load-acquires the current pointer once per callback and never touches the
CRDT, allocates, locks, or does I/O. Validated in P0-E: 200k swaps, zero
torn reads, ≤6.3 µs to read a 512-param snapshot.

## Hard invariants (violation = broken contract)

1. **Immutable after publish.** Once a snapshot pointer is stored, its
   bytes never change. Edits produce a *new* snapshot.
2. **Self-contained.** No pointers back into CRDT/mutable state. All data
   (params, routing, clip refs, sample data handles) is owned by or
   stably referenced from the snapshot for its whole lifetime.
3. **No allocation on read.** The consumer reads plain arrays/POD; every
   collection is pre-sized at compile time on the message thread.
4. **Stable audio-source handles.** Clip audio is referenced by a handle
   into a ref-counted, message-thread-managed sample cache (backed by the
   C3 asset store). The handle stays valid until the snapshot retires.
5. **Monotonic versions.** `version` strictly increases per publish.

## Publication protocol

- Single producer (message thread), single consumer (RT thread).
- Producer: build snapshot fully, then `store(ptr, release)`.
- Consumer: `load(acquire)` **once** at callback entry; use that pointer
  for the entire callback even if a newer one is published mid-callback.
- **Retirement:** the RT thread pushes the just-replaced pointer onto a
  lock-free SPSC return queue; the message thread drains it and frees
  retired snapshots. RT never calls `delete`. (Spike used a graveyard;
  product uses the queue.)

## Shape (language-agnostic sketch)

```
Snapshot {
  version:      u64
  sampleRate:   f64                 // engine render rate (project rate; per-client SRC upstream)
  tempoMap:     [{ tick, bpm }]     // for sample↔musical time
  masterBus:    BusNode
  tracks:       [TrackNode]         // flattened, topologically ordered
}

TrackNode {
  id:           StableId
  gain, pan:    f32
  clips:        [ClipInstance]      // only clips overlapping a reasonable render horizon
  chain:        [PluginNode]        // ordered; realized DSP or stem substitution
  routing:      [SendEdge]          // resolved bus targets (indices into tracks/buses)
  pdcDelay:     u32                 // samples, precomputed for this node
}

ClipInstance {
  source:       AudioSourceHandle   // into sample cache (C3-backed) OR
  stem:         AudioSourceHandle?  // substituted stem for missing-plugin segments (§5.3)
  startSample:  i64                 // timeline position, engine-rate samples
  offset:       i64                 // into source
  length:       i64
  gain:         f32
  fadeIn/Out:   FadeSpec
  warp:         [WarpMarker]?
}

PluginNode {
  slotId:       StableId
  kind:         Realized | StemSubstituted | Missing
  processorRef: PluginProcessorHandle?   // live DSP instance (Realized only)
  bypass:       bool
  pdcDelay:     u32
}
```

## Explicitly NOT in the snapshot

- CRDT structures, op logs, undo stacks, presence — message/UI layer only.
- Plugin **opaque state blobs** — applied to the live processor instance
  off the RT thread (§5.2); the snapshot references the processor, not the
  blob.
- LIVE monitoring toggle — local RT flag delivered by a **separate**
  single-value atomic, not the synced snapshot (§4.4), since it must not
  ride the CRDT.
- Anything requiring allocation to interpret.

## Change policy

Field-additive changes bump minor. Any change to invariants 1–5 or the
publication protocol bumps major and requires re-review by both the engine
and sync owners. A compatibility test asserts the RT consumer performs
zero allocations/locks against a fixture snapshot (CI, per DEVELOPMENT §6).
