# Interface Contracts (C1 / C2 / C3)

The three frozen boundaries that let the engine, sync, and UI workstreams
proceed in parallel through P1+ without shared code (DEVELOPMENT.md §1
principle 3, §6). Each is a **versioned artifact**: changes are reviewed
events, and each has a compatibility gate in CI.

| | Contract | Boundary | Compatibility gate |
|---|---|---|---|
| **C1** | [Engine snapshot](C1-engine-snapshot.md) | state/sync → RT audio engine | RT consumer does zero alloc/locks against fixture snapshots |
| **C2** | [Op / wire schema](C2-op-wire-schema.md) | client ↔ sync server | recorded op-trace replay corpus converges |
| **C3** | [Asset API](C3-asset-api.md) | client ↔ asset store | hash round-trip + resume-after-restart |

All three are **v1.0.0 draft, frozen at G0**. They are informed by the P0
spike findings ([sync](../../spikes/sync/FINDINGS.md),
[engine](../../spikes/engine/FINDINGS.md)).

## G0 decision record

Gate G0 (end of P0) closes four decisions (DEVELOPMENT.md §8):

| Decision | Outcome | Basis |
|---|---|---|
| **CRDT library** | **Yjs** | P0-S: op sizes, offline reconcile, and native per-user undo all pass; no cracks that would trigger an Automerge eval |
| **Engine language** | **C++ / JUCE** | P0-E: Archetype hosts on first try — 36 ms load, 2249 params, 7.4 KB/0.3 ms state blob, DSP at ~4% RT budget; iLok honored in-host |
| **UI shell** | **JUCE-native** (recommended) | Engine is JUCE; a native shell avoids a second language runtime and an IPC boundary on the hot UI↔engine path. Web shell (Tauri) stays a revisit-only fallback if UI velocity demands it. |
| **Contracts C1/C2/C3** | **drafted + versioned** (this dir) | — |

Open questions deferred past G0 per plan: stem-render granularity and CLAP
timing → reviewed at G2; MIDI note-level concurrency, comments schema,
loudness presets → G3/v1.x (PLAN.md §13).

## Outstanding before P1 code

- Re-run `engine_spike` with a real audio interface to capture honest
  input-latency numbers for §4.2 (non-blocking for P1 playback; needed by
  P3). Current numbers are AirPods/Bluetooth and unusable for tracking.
