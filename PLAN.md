# Collaborative DAW — Engineering Plan

A multiplayer digital audio workstation for **music production, not live
jamming**. Multiple people open the same project, see each other's edits in
real time, and work on different tracks simultaneously — while each user's
machine runs its own native, low-latency audio engine. Think "Google Docs
for the session file, native DAW for the sound."

---

## 1. Product vision & scope

### In scope (v1)
- Native desktop DAW (Mac + Windows first; Linux later) with multi-track
  audio + MIDI recording and non-destructive editing
- Real-time collaborative editing of **project state** (tracks, clips,
  automation, plugin settings, mixer) with presence indicators
- Per-clip edit locking — one editor per clip at a time, everyone views live
- Plugin hosting (VST3/AU, CLAP tracked) with cross-user plugin-ownership
  handling via rendered stems
- LIVE input monitoring mode for auditioning instruments through plugin
  chains before recording
- Export to `.wav` and `.m4a`

### Explicitly out of scope (v1)
- **Live audio jamming between remote users.** Network-latency-bound,
  research-grade problem (see Jamulus/JamKazam); collaborators jam in
  person. No raw live audio streams cross the network.
- Server-side plugin execution (EULA/licensing minefield — most plugin
  licenses are single-user/single-machine)
- Video export (`.mp4` was shorthand; the real target is `.m4a` audio)
- Mobile clients

### Guiding principles
1. **The audio thread is sacred.** Nothing about collaboration may ever
   block, allocate, or lock on the real-time audio path.
2. **Project state is a shared document; audio is local.** Sync data,
   not sound. Every user renders their own mix from synced state plus
   synced audio files/stems.
3. **Conflicts are prevented by design (locks), not resolved after the
   fact** — except where CRDTs make merging safe and automatic.
4. **Degrade gracefully.** Missing plugin? Show it, play the stem. Offline?
   Keep editing, merge on reconnect. Collaborator crashes mid-edit? Lock
   expires in 1 minute.

---

## 2. System architecture

```
┌────────────── User A machine ──────────────┐
│  UI thread ── Message/state thread ── RT audio thread
│      │              │                      │
│      │        CRDT replica ── op log       │ lock-free FIFO /
│      │              │                      │ atomic snapshot swap
│      └── plugin sandbox processes ─────────┘
└──────────────────┬─────────────────────────┘
                   │ WebSocket (CRDT ops, presence, locks)
                   │ + blob/asset transfer (audio files, stems, plugin blobs)
             ┌─────┴─────┐
             │   Sync    │  authoritative for: locks, save snapshots,
             │  server   │  version history, asset storage, membership
             └─────┬─────┘
                   │
┌──────────────────┴─────────────────────────┐
│              User B machine (same)         │
└────────────────────────────────────────────┘
```

### 2.1 Client: three-layer split

| Layer | Runs on | Responsibilities |
|---|---|---|
| **UI** | UI thread | Arrangement/mixer/piano-roll views, presence cursors, lock badges |
| **State/sync** | Message thread(s) | CRDT replica, op log, lock client, asset up/download, autosave, undo stacks |
| **Audio engine** | RT thread + worker pool | Playback graph, recording, monitoring, plugin DSP, metering |

The state layer never touches the RT thread directly. State changes are
compiled into an immutable "engine snapshot" (the flattened playback graph:
clip list, routing, param values) and handed to the audio thread via **atomic
pointer swap** — the RT thread always reads a complete, consistent snapshot
and never waits on a lock. Retired snapshots are garbage-collected on the
message thread via a lock-free return queue. This is the established
best-practice pattern for DAW engines (dedicated RT thread, lock-free
communication, no allocation in the callback, FTZ/DAZ denormal protection,
SIMD bus mixing).

### 2.2 Sync server

Deliberately thin — it is *not* an audio server:
- **Relay + persistence** for CRDT ops (fan-out to connected peers, durable
  op log for late joiners and offline catch-up)
- **Authoritative lock service** (grants, renewals, 1-minute expiry —
  server-side enforcement prevents split-brain locks)
- **Asset store** (recorded audio files, rendered stems, plugin state blobs,
  samples) — content-addressed, so identical assets sync once
- **Save snapshots & version history**
- **Project membership/auth**

Client remains fully functional offline against its local replica; on
reconnect, CRDT merge semantics reconcile (locks, however, cannot be
acquired offline — offline edits to lockable objects are staged and applied
only if the lock is free on reconnect, otherwise surfaced as a conflict for
the user to resolve).

### 2.3 What syncs, and how

| Data | Mechanism | Granularity |
|---|---|---|
| Track list/order/type, clip metadata (position, length, fades, gain, warp markers) | CRDT | field-level merge |
| Automation lanes | CRDT | point-level |
| Plugin chain structure + **numeric parameters** | CRDT | per-parameter |
| Plugin **opaque state blobs** | versioned atomic blob (LWW + version counter), outside field-level CRDT | whole-blob replace |
| Mixer (routing, sends, levels) | CRDT | field-level |
| Audio files / recorded takes / rendered stems | content-addressed asset transfer | whole-file, chunked, resumable |
| Presence (cursors, playhead, selection, who's monitoring/recording) | ephemeral pub/sub — never persisted | transient |
| Edit locks | server-authoritative lease | per-object |

**Never synced:** raw live audio streams; plugin binaries; per-user system
settings (see §9); LIVE monitoring toggles (local, though a presence badge
may show "A is monitoring/recording").

**CRDT library:** Yjs and Automerge are both production-proven at far
higher op rates than a DAW generates (tens of thousands of ops/sec in
current benchmarks; a busy arrangement session is orders of magnitude
below that). Lean **Yjs** (maturity, subdocument support for per-track
partitioning, y-websocket ecosystem) unless the implementation language
pulls toward Automerge (first-class Rust core). Decide at prototype time;
the schema below is library-agnostic.

### 2.4 Project state schema (sketch)

```
Project
├─ settings: { tempoMap, timeSig, sampleRate, trackSoftCap, autosavePolicy, defaultExport }
├─ tracks: Map<id, Track>         // keyed by id + fractional-index `ord` field;
│                                 // NOT a CRDT list — concurrent list-moves
│                                 // duplicate entries (P0-S finding; see C2)
│   └─ Track { id, name, type: audio|midi|bus, color,
│              clips: List<Clip>, chain: List<PluginSlot>,
│              mixer: { gain, pan, sends[], routing } }
├─ Clip (audio) { id, assetRef, start, offset, length, gain,
│                 fadeIn/Out, warpMarkers[], lockable ✓ }
├─ Clip (midi)  { id, notes: CRDT set, start, length, lockable ✓ }
├─ PluginSlot   { id, pluginIdent {name, vendor, format, uid},
│                 ownerUserId, params: Map<paramId, float>,   // CRDT
│                 stateBlob: { version, assetRef },            // atomic
│                 renderedStemRef,                             // for non-owners
│                 automation: Map<paramId, Lane> }
└─ meta: { members[], versionHistory[] }
```

Every op carries an author id — required for per-user undo (§8) and for
presence/attribution UI.

---

## 3. Collaboration model

### 3.1 Locking (decided)
- **Scope: per-clip** (and per-plugin-instance for blob-state edits). One
  user may modify a given clip at a time — move, trim, split, gain, fade,
  destructive edit. Two users on different clips of the *same track* is
  fine; different tracks is completely unrestricted.
- **Acquisition:** implicit, on edit-gesture start (mouse-down on a clip
  edge, opening a plugin editor for a blob-state plugin). No modal
  "check-out" ceremony.
- **Release:** on gesture end, or **auto-expiry after 1 minute of
  inactivity** from the holding client (heartbeat-renewed lease; covers
  crashes and closed laptops). Server is the single authority.
- **Everyone always sees current state** — locks restrict writing, never
  viewing. Locked clips render with the holder's presence color + name.
- Lock denial UX: brief non-blocking toast ("Alex is editing this clip"),
  never a modal.

### 3.2 Presence
- Live cursors/selections and playhead positions per user, colored
- "Who is where": track-level indicators for viewing/editing/monitoring/
  recording
- Timeline-anchored comments/annotations (v1.x, but schema-reserve now)

### 3.3 Concurrent MIDI editing
MIDI clips are lockable like audio clips (decided: one editor per clip).
Note-level CRDT merging inside a clip is technically feasible but v2 —
per-clip locks keep the mental model uniform.

---

## 4. Audio engine

### 4.1 Threading model (industry best practice)
- **RT audio thread**: device callback only — reads the current engine
  snapshot, pulls pre-fetched audio, runs plugin `process()`, mixes buses.
  No locks, no allocation, no file I/O, no logging.
- **Message/state thread**: owns mutable project model, compiles engine
  snapshots, atomic-swaps them in.
- **Worker pool**: disk streaming/prefetch, waveform peak generation,
  time-stretch pre-render, background stem rendering, plugin scanning.
- Denormal protection (FTZ/DAZ), pinned memory for stream buffers,
  SIMD-mixed buses.

### 4.2 Device I/O layer
- Abstraction over **Core Audio** (macOS), **ASIO + WASAPI** (Windows),
  **JACK/ALSA** (Linux, later). Candidates: JUCE `AudioDeviceManager`,
  RtAudio, PortAudio, or CPAL if Rust.
- Sample rate / buffer size are **per-user local** (system settings) —
  each collaborator's hardware clock is independent; the *project* sample
  rate governs asset rendering, with per-client SRC when hardware differs.
- **Input latency is a first-class, surfaced concept**: round-trip latency
  for interface-connected instruments (guitar etc.) is standard and
  hardware/driver-dependent. Expose buffer-size ↔ latency tradeoff plainly
  in system settings (e.g. "128 samples ≈ 2.9 ms @ 44.1k"), report
  measured/declared device latency, and apply automatic **recording
  latency compensation** (align recorded takes by reported input+output
  latency) plus standard **plugin delay compensation (PDC)** across the
  graph.

### 4.3 Recording & editing
- Multi-track simultaneous recording, audio + MIDI
- Punch in/out; loop recording with **take lanes and comping**
- Non-destructive: clip gain, fades/crossfades, slip, split/join,
  time-stretch/warp (elastique-style markers)
- New takes become locally-recorded assets that upload in the background;
  collaborators see a placeholder clip immediately ("recording…/syncing…")
  that becomes playable when the asset lands

### 4.4 LIVE monitoring mode (decided)
- **Per-track toggle, distinct from record-arm.** ON: the user hears their
  live input processed through that track's full plugin chain in real time
  — for dialing tones and debugging before committing a take. OFF: input
  is not monitored at all, even with signal present (avoids double-monitor
  phase/feedback against interface direct monitoring).
- **Local-only state** — never synced (it's a personal monitoring choice),
  though presence may show a "monitoring" badge to others.
- Monitoring path bypasses PDC-heavy lookahead where possible to minimize
  felt latency.

### 4.5 MIDI
- Hardware + virtual MIDI I/O; MIDI learn for controllers
- **MPE** support (modern controllers)
- MIDI clock out / MTC for hardware sync; Ableton Link considered for
  tempo-sync with other local apps

### 4.6 Mixer
- Unlimited buses, sends (pre/post), sidechain routing
- Automation: per-parameter lanes, touch/latch/write modes
- Full PDC across arbitrary routing

---

## 5. Plugins

### 5.1 Formats & hosting
- **VST3 + AU at launch** (covers effectively the whole commercial
  ecosystem, including Neural DSP). **CLAP hosting on the roadmap** — it's
  open-governance and technically attractive (per-voice modulation,
  thread-pool cooperation), but as of now only ~hundreds of plugins and
  ~15 DAWs support it; VST3 remains the default reality. Design the host
  abstraction so a CLAP backend slots in without touching sync code.
- **Out-of-process sandboxing from day one.** Plugins crash; in a
  *collaborative* session a crash that kills the app also drops locks and
  presence for everyone. Host each plugin (or per-vendor group) in a
  sandbox process bridged over shared memory; a crashed plugin shows a
  "crashed — restart" chip instead of taking down the session.
- Plugin scanner runs out-of-process (industry standard — scans are the
  #1 crash source).

### 5.2 State sync — hybrid model (decided)
- **Numeric parameters** (the plugin's exposed automatable params): sync
  live via CRDT per-parameter; drive automation lanes; mergeable.
- **Opaque state blobs**: complex commercial plugins — **Neural DSP's
  Archetype line included** (JUCE-based; presets serialize the full rig:
  amp model, cab/IR selection, internal routing, gate) — store their real
  state via VST3/AU `getState`/`setState` as an opaque binary blob. The
  exposed numeric param list is only a *subset* of the blob, so
  numeric-only sync silently loses state. Therefore, **from the outset**:
  - Blob syncs as an atomic unit: version counter + last-write-wins,
    stored content-addressed in the asset store, referenced from the
    PluginSlot.
  - Blobs are not mergeable → editing a blob-state plugin takes the same
    **one-editor lock** as clips (acquired when the plugin editor opens).
  - Debounce blob capture (e.g. on editor close, on param-gesture end, and
    on a rolling timer) — some plugins produce large states; don't snapshot
    per-knob-tick.

### 5.3 Cross-user plugin ownership (decided)
When user A uses a plugin user B doesn't have installed/licensed:
- B **never runs the plugin**. B sees the slot as present-but-locked:
  *"Archetype: Gojira — owned by Kyle, not installed"* — with A's synced
  param values and automation visible read-only.
- B **hears the effect via rendered stems**: A's client background-renders
  the wet output of the affected track segment whenever the plugin state
  or upstream content changes (debounced), uploads it as a stem asset, and
  B's engine plays the stem in place of live DSP for that chain segment.
- Stems persist — B hears the correct mix even when A is offline.
- No remote/server plugin execution, ever (licensing).
- Render granularity v1: per-track "frozen tail" from the first
  unavailable plugin onward (simple, correct). Smarter per-slot diffing
  is a later optimization.

This doubles as a **freeze/bounce-in-place feature for everyone** (CPU
relief), so build it as one mechanism: "freeze from slot N," with
auto-freeze-for-peers being a policy on top.

---

## 6. Rendering & export (decided: client-side)

- **All rendering is client-side.** Each user renders locally with the
  plugins they own; missing-plugin segments resolve to synced stems (§5.3),
  so any member can produce the full, correct mixdown.
- Offline (faster-than-real-time) bounce on the worker pool.
- **Formats: `.wav`** (PCM 16/24/32f, project or chosen rate, the lossless
  interchange path) **and `.m4a`** (AAC — explicitly audio-only; the early
  "mp4" note meant the audio codec, not a video container).
- Stem export (per-track/per-bus) and loudness-normalized export presets
  (e.g. −14 LUFS streaming target) are cheap adds once the bounce path
  exists — v1.x.

---

## 7. Persistence: current state, saves, versions

Three layers, decided as a hybrid model:

1. **Current state (live)** — the CRDT document + op log. Updates
   per-edit, in real time, shared by all connected users; survives client
   restarts via the server's op log. "Unsaved" edits are never lost by
   disconnect — saving is about *marking*, not about durability.
2. **Save state (snapshots)** — named, durable snapshots of current state:
   - **Auto-save** (project setting): default **every 5 minutes or every
     ~20 edits, whichever first** (both knobs configurable; matches
     standard editor conventions)
   - **Manual save**: **Cmd+S** (mac) / **Ctrl+S** (win/linux) — available
     to every collaborator; saves the shared current state
   - Snapshots power version history: browse, diff (track/clip level),
     restore-as-copy. Export builds from current state but version history
     is snapshot-granularity.
3. **Undo — per-user, Google Docs-style (decided)** — Cmd/Ctrl+Z steps back
   through **your own edits only**, never a collaborator's. Implementation:
   author-tagged op log with selective inverse application (undo an op
   even when later ops from others exist — CRDT inverse ops make this
   tractable; where an inverse would collide with a lock another user now
   holds, surface it rather than force it). Undo stack is transient
   (memory + local spill), separate from save snapshots; depth
   configurable.

---

## 8. Tracks & limits (decided)

- **Unlimited tracks** architecturally.
- **Soft cap in project settings** (warn/confirm above threshold, never
  hard-block) — protects collaborators on weaker machines; the cap is a
  shared project decision, which is exactly why it lives in project
  settings, not system settings.

---

## 9. Settings model (decided): two scopes

| | **Project settings** (synced, per-project) | **System settings** (local, per-user) |
|---|---|---|
| Examples | tempo/time-sig, project sample rate, track soft cap, autosave policy, default export format | light/dark mode, audio interface + buffer size, MIDI device mapping, monitoring prefs, UI layout, undo depth |
| Storage | inside the CRDT project doc | local config file |
| Sync | yes — everyone shares them | never |

---

## 10. Technology candidates

| Concern | Leading option | Alternates |
|---|---|---|
| Language (engine) | **C++ (JUCE)** — mature hosting of VST3/AU, device I/O, battle-tested | Rust (CPAL + clack/vst3-rs; stronger safety, thinner plugin-host ecosystem) |
| UI | JUCE, or web-tech shell (Tauri/Electron) over native engine | Qt |
| CRDT | **Yjs** (via native port/bridge) | Automerge 2 (Rust core — pairs well if engine is Rust) |
| Transport | WebSocket + protobuf/flatbuffers ops | WebTransport later |
| Asset store | S3-compatible object store, content-addressed (BLAKE3) | — |
| Server | Single Go/Rust/Node service: relay + lock lease + snapshot + auth | — |

The single biggest fork in the road is **C++/JUCE vs Rust**: JUCE buys
plugin hosting + device abstraction immediately (fastest path to a working
DAW), Rust buys memory safety on a codebase with a hostile concurrency
profile. Recommendation: prototype the sync layer language-agnostically and
build the engine spike in JUCE — plugin hosting is the risk you can't
shortcut.

---

## 11. Milestones

> Execution sequencing — phase ordering, parallel workstreams, exit
> criteria, and deliberate re-orderings of these milestones — lives in
> [DEVELOPMENT.md](DEVELOPMENT.md).

1. **M0 — Engine spike**: play/record multitrack audio locally, VST3/AU
   hosting in-process, LIVE monitoring toggle, latency compensation.
   *(No collab.)*
2. **M1 — Sync core**: CRDT project doc, two clients editing track/clip
   layout live, presence cursors, server relay + op log, offline/reconnect.
3. **M2 — Locks + assets**: per-clip locks with 1-min lease, recorded-take
   upload/placeholder flow, content-addressed asset store.
4. **M3 — Plugin sync**: numeric param CRDT sync, opaque blob versioning
   (test target: a Neural DSP Archetype plugin), plugin-editor lock,
   sandboxed hosting.
5. **M4 — Ownership stems**: freeze-from-slot rendering, auto-stem for
   non-owners, "owned by X" UI.
6. **M5 — Persistence & undo**: autosave + Cmd/Ctrl+S snapshots, version
   history browse/restore, per-user undo.
7. **M6 — Export & polish**: wav/m4a bounce, soft-cap setting, settings
   split, MIDI editing + MPE, comping UX.

---

## 12. Resolved decisions (log)

- Production tool, **no live jamming** — jam in person
- Live-synced project state; audio crosses the wire only as files/stems
- **Per-clip locks**, one editor per clip; unrestricted viewing; different
  tracks fully concurrent; **1-minute lock auto-expiry**
- **Client-side rendering per user**; no server-side plugin execution
- Plugin state sync is **hybrid: numeric params (CRDT) + opaque blobs
  (atomic versioned)** — required from day one for **Neural DSP** support
- **Per-user undo** (Google Docs-style), separate from save state
- **Hybrid save model**: live current state ≠ save snapshots; autosave
  (~5 min / ~N edits, project setting) + Cmd/Ctrl+S manual save by anyone
- Export **`.wav` + `.m4a`** (no video container)
- **Unlimited tracks** with project-settings **soft cap**
- **Project settings** (synced) vs **system settings** (local) are separate
- **LIVE monitoring mode**: per-track, local-only, separate from record-arm
- Surface **interface input latency** honestly; buffer-size tradeoff in
  system settings; automatic recording latency compensation + PDC

## 13. Open questions

- ~~Engine language~~ — **closed at G0: C++/JUCE** (P0-E spike; see docs/contracts/README.md)
- ~~CRDT library~~ — **closed at G0: Yjs** (P0-S spike; see docs/contracts/README.md)
- MIDI note-level concurrent editing (v2?) vs per-clip lock only (v1 ✓)
- Stem render granularity beyond "freeze from first missing slot"
- Comments/annotations timeline schema (reserve now, build v1.x)
- Loudness-normalized export presets (v1.x)
- CLAP hosting timing — track adoption; revisit once majors ship support
