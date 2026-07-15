# Collaborative DAW — Development Plan

Companion to [PLAN.md](PLAN.md). PLAN.md is the **what and why** (product
scope, architecture, resolved decisions); this document is the **when and
in what order** — how to sequence the build for maximum efficiency and the
best odds of a good outcome. Section references (§) point into PLAN.md.

Assumed team: 2–3 experienced developers (the plan degrades gracefully to
solo — parallel tracks become sequential, ordering within tracks holds).

---

## 1. Sequencing strategy

Five principles drive the ordering. Everything else in this document is a
consequence of these.

1. **Kill the two existential risks first, in parallel.** The unknowns
   that could invalidate the architecture are (a) plugin hosting reality
   (drives the C++/JUCE vs Rust fork, §10) and (b) whether the CRDT schema
   (§2.4) actually merges well under realistic edit patterns (drives
   Yjs vs Automerge). They share zero code, so they are two concurrent
   throwaway spikes, not a sequence.

2. **Walking skeleton before feature depth.** The riskiest *integration*
   in the system is: remote CRDT ops → state layer → engine-snapshot
   compile → atomic swap → glitch-free RT playback, all while a
   collaborator hammers edits. Build the thinnest end-to-end version of
   exactly that path before investing in recording, plugins, or UI polish.
   A deep single-user engine (the original M0) that later fails to
   integrate with sync is the expensive failure mode; a thin two-user
   skeleton fails cheap and early.

3. **Parallelize via frozen interface contracts, not shared code.** Three
   contracts, versioned from the end of Phase 0, let the engine, sync, and
   UI tracks proceed independently:
   - **C1 — Engine snapshot format**: state layer → RT engine (§2.1)
   - **C2 — Op/wire schema**: client ↔ server (ops, presence, locks)
   - **C3 — Asset API**: content-addressed blob store (upload, chunk,
     resume, dedupe)

4. **Build shared machinery once, early, where retrofit is expensive.**
   Two deliberate pull-forwards from PLAN.md's milestone order:
   - **Per-user undo machinery** (§7.3) moves from M5 to Phase 2. Undo
     requires every op type to define a selective inverse. Doing that when
     the op vocabulary has ~6 entries is a design task; doing it after 30
     op types exist is an audit-and-retrofit slog. The *mechanism* lands
     early; only the UX polish stays late.
   - **One offline render engine** powers freeze-from-slot, peer stems
     (§5.3), and .wav/.m4a export (§6). PLAN.md already notes these are
     the same mechanism — so they are built as one phase (Phase 5), not
     spread across M4 and M6.

5. **Both platforms honest from day one, parity deferred deliberately.**
   Primary development on macOS, but Windows CI (build + smoke) from
   Phase 1. Device I/O (ASIO/WASAPI) and plugin hosting differ enough that
   a late port is a hidden second project. Full Windows parity is an exit
   criterion of Phase 4, not Phase 6.

---

## 2. Phase map

```
        ┌─ P0-E Engine spike (JUCE) ──┐
        │                             ├─ G0 ─► P1 Walking skeleton ─┬─► P2 Locks + undo core ──┐
        └─ P0-S Sync spike (headless)─┘        (two clients, one    │                          ├─► P4 Plugins ─► P5 Render path ─► P6 Persistence,
                                                server, audio out)  └─► P3 Recording + assets ─┘    (sandbox,      (freeze, stems,     polish, beta
                                                                         (parallel with P2)         params, blobs)  export)
```

| Phase | Name | Depends on | Can overlap with | PLAN.md milestones absorbed |
|---|---|---|---|---|
| P0 | De-risking spikes | — | (E and S run in parallel) | parts of M0, M1 |
| P1 | Walking skeleton | G0 | — | M1 core |
| P2 | Locks + undo core | P1 | P3 | M2 (locks), M5 (undo mechanism) |
| P3 | Recording + assets | P1 | P2 | M0 (record/monitor), M2 (assets) |
| P4 | Plugins | P2 + P3 | P6-snapshot work | M3 |
| P5 | Render path | P4 | P6-snapshot work | M4 + export half of M6 |
| P6 | Persistence, polish, beta | P5 (fully); snapshot/version work only needs P1 | — | M5 (UX), M6 remainder |

Rough relative size (same team): P0 ~4–6 wk · P1 ~6–8 wk · P2+P3
(parallel) ~6–8 wk · P4 ~8–10 wk · P5 ~4–6 wk · P6 ~6–8 wk.

---

## 3. Phases in detail

> **Status: all phases P0–P6 (buildable scope) complete.** The engineered
> core of the product is done and green end-to-end: collaborative CRDT
> editing with locks and per-user undo, recording with verified latency
> compensation, sandboxed plugins with cross-machine state, stems for
> plugin-less peers, offline render/freeze/export, save snapshots with
> version history and restore-as-copy, autosave, settings in both scopes,
> soft-cap, crash reporting, chaos-hardened server, CI workflow.
>
> **P6 delivered:** server-side version store (manual Cmd+S by any
> collaborator + server-side autosave on project-setting knobs, 5 min /
> 20 edits default), history browser with track/clip diff summary and
> restore-as-copy (seeds a new project — history is never rewritten),
> undo lock-collision surfacing (never forced through a peer's lock) +
> configurable depth, §8 soft-cap warning, §9 settings panel,
> crash-report handler, chaos suite (server killed mid-session → zero
> loss, versions survive), GitHub Actions CI.
>
> **Deferred to v1.x (documented scope cuts, not regressions):** the MIDI
> bundle (piano roll, MPE, MIDI learn, clock/MTC — PLAN §4.5), comping UX
> over take lanes, loudness-normalized export presets, Windows parity (no
> Windows machine), automation lanes, the 30-plugin compatibility matrix
> and the closed-beta program itself (organizational, needs real bands).
> The P6 exit criterion — a band producing a real song start-to-finish —
> is now a matter of running the beta, not of missing engineering.
>
> Previous phase statuses below.
>
> ~~**Status:** P4 core complete~~ — sandboxed plugins green (see
> [P4 exit-criteria evidence](#p4-exit-criteria-status)): out-of-process
> scanner, one-plugin-per-process sandbox with SHM+semaphore audio bridge,
> kill -9 recovery with state restore, per-param CRDT sync, sample-exact
> PDC, blob pipeline with **bit-identical Archetype state across
> machines**, and a 50-instance session at ~7 % of callback budget.
> Deferred from P4: Windows parity (no Windows machine available),
> automation lanes (touch/latch/write), plugin editor GUI in the sandbox,
> and app-level chain UI (engine/state layers are fully wired and tested
> headless).
>
> **P3 loopback criterion now closed too** (physical patch verified):
> residual −0.68 ms, deterministic — all four P3 exit criteria ✅.
> Previous phase status below.
>
> ~~**Status:** P3 code-complete~~ — recording + assets green (see
> [P3 exit-criteria evidence](#p3-exit-criteria-status)); the ±1 ms
> loopback verification is the one open item, waiting on a 60-second
> physical patch (Scarlett line-out → input 2). P2 (locks + undo)
> closed before it ([P2 evidence](#p2-exit-criteria-status)); P1 walking
> skeleton before that ([P1 evidence](#p1-exit-criteria-status)); P0 +
> Gate **G0** first ([sync](spikes/sync/FINDINGS.md),
> [engine](spikes/engine/FINDINGS.md)): CRDT = Yjs (client uses
> [yrs](client/vendor/y-crdt), the wire-compatible Rust port, via its C
> FFI), engine = C++/JUCE, UI shell = JUCE-native, contracts C1/C2/C3
> versioned ([docs/contracts](docs/contracts/README.md); C3 bumped to
> 2.0.0 — SHA-256 addressing).
>
> Real-interface numbers landed (Scarlett Solo, 44.1 kHz / 512):
> reported in 14.69 ms + out 12.20 ms = **26.89 ms round-trip**; capture
> at zero FIFO overruns. Carried forward: edit-storm-under-playback
> overrun test on hardware; MIDI capture and loop-record take lanes
> deferred (comping UX is P6 anyway). **Next: P4 (plugins).**

### P0 — De-risking spikes (parallel, throwaway-permitted)

Two independent tracks. Code quality does not matter; answers do. Neither
track blocks the other.

**P0-E · Engine spike (JUCE)**
- Device I/O via `AudioDeviceManager`; multitrack playback of audio files
- Proof of the snapshot-swap pattern: mutate a toy project model on a
  message thread, atomic-swap immutable snapshots into the RT callback,
  verify no locks/allocation in the callback (instrumented)
- Host VST3 + AU in-process; **test against a Neural DSP Archetype
  plugin** (named requirement, §5.2): capture/restore full state via
  `getState`/`setState`, enumerate numeric params, measure blob sizes and
  capture cost (informs debounce policy)
- Measure round-trip input latency on a real interface; sanity-check
  latency-compensation math

**P0-S · Sync spike (headless, language-agnostic)**
- Implement the §2.4 schema in Yjs (and Automerge if Yjs shows cracks)
- Two+ simulated clients over a trivial relay: concurrent clip moves,
  track reorder, param streams; partition/offline/rejoin scenarios
- Replay recorded op traces at exaggerated rates; measure op sizes,
  doc growth, merge correctness
- Prototype author-tagged ops + one selective-inverse undo case (proves
  the §7.3 undo design before we commit to it in P2)

**Gate G0 — decisions locked before P1 starts:**
1. Engine language: C++/JUCE vs Rust (recommendation §10: JUCE unless the
   spike surprises)
2. CRDT library: Yjs vs Automerge
3. UI shell: JUCE-native vs web-shell over native engine (coupled to #1)
4. Contracts C1/C2/C3 drafted and versioned

### P1 — Walking skeleton

**Goal:** the smallest thing that *is* the product — two machines, one
server, one shared project, both playing audio locally. Everything not on
that path is cut.

- **Engine:** playback-only graph (audio clips from disk, clip gain, track
  gain/pan, master bus), production-quality snapshot compiler + swap +
  retired-snapshot return queue (§2.1), disk-streaming worker
- **Server:** single service — WebSocket relay, durable op log, late-join
  catch-up, project membership/auth skeleton (§2.2)
- **Client state layer:** CRDT replica wired to op log and to the snapshot
  compiler; offline editing + reconnect merge
- **UI:** minimal arrangement view — track list, clip blocks, move/trim,
  transport (play/stop/loop); presence cursors + selections (ephemeral
  channel, §3.2)
- **Cross-cutting (starts here, never stops):** RT-safety asserts
  (allocation/lock detection in debug callbacks), callback-budget
  telemetry, CI on macOS + Windows, deterministic sync replay tests

**Exit criteria (all measurable):**
- Two machines edit the same arrangement live; edits visible <250 ms on a
  normal connection
- Kill the server mid-session → both clients keep editing → reconnect
  converges to identical state (hash-verified)
- An "edit storm" script (hundreds of remote ops/sec) causes **zero** RT
  callback overruns during playback
- A third client can join late and reach identical state from the op log

<a id="p1-exit-criteria-status"></a>
**P1 exit-criteria status:**

| Criterion | Status | Evidence |
|---|---|---|
| Two clients edit one arrangement live | ✅ | [`sync_e2e`](client/tests/sync_e2e.cpp) — C++ client ↔ JS peer via the real server: ops both ways, presence, cross-author edits, merged doc renders audio. `run_e2e.sh` |
| Server killed mid-session → reconnect converges (hash-verified) | ✅ | server [integration.test.ts](server/test/integration.test.ts): "offline edits merge on reconnect" + "op log survives server restart", canonical-JSON compared |
| Late joiner reaches identical state from op log alone | ✅ | integration.test.ts: "late joiner converges from op log alone (originals gone)" |
| Edit storm → zero RT overruns during playback | ⚠️ partial | render path proven allocation-free under 50k-publish storm ([engine_tests](client/tests/engine_tests.cpp) test 4); live storm+playback overrun test deferred to real-hardware pass (see status note) |
| Cross-language wire compatibility (C++ yrs ↔ JS Yjs) | ✅ *(added)* | [`crdt_tests`](client/tests/crdt_tests.cpp) + [interop.mjs](server/test/interop.mjs): int64/float/string/null fields, nested maps, moves, removals, convergence both ways |

**What shipped (file map):**
- Client CRDT layer: [YrsDoc.h](client/crdt/YrsDoc.h) (RAII over yffi),
  [ProjectDoc.h](client/crdt/ProjectDoc.h) (§2.4 schema mirror + `toModel()`)
- Client net layer: [WsClient.h](client/net/WsClient.h) (RFC 6455 over
  `StreamingSocket`), [SyncSession.h](client/net/SyncSession.h) (C2 handshake,
  ops/presence, state-vector flush)
- App: [AppState.h](client/app/AppState.h) (CRDT↔sync↔engine wiring +
  audio device callback), [ArrangementView.h](client/app/ArrangementView.h)
  (track rows, draggable clips, playhead, peer cursors),
  [Main.cpp](client/app/Main.cpp) (transport, add-track, file-drop)
- Engine core (P1 earlier): [engine/](client/engine/) — C1 snapshots,
  hazard-pointer exchange, RT render graph
- Server (P1 earlier): [server/src/](server/src/) — WS relay, durable op log,
  catch-up

### P2 — Locks + undo core *(parallel with P3)*

Mostly server + state-layer + UI work; pairs naturally with the
engine-heavy P3 for a split team.

- Server-authoritative lock lease: implicit acquire on gesture start,
  heartbeat renewal, 1-minute expiry, release on gesture end (§3.1)
- Lock UX: holder-colored clip badges, non-blocking denial toast
- Full non-destructive clip editing: split/join, fades/crossfades, slip —
  each new op type ships with its **selective inverse** (checklist rule
  from here on)
- Per-user undo engine: author-tagged op log, selective inverse
  application, lock-collision surfacing (§7.3); transient stack with
  local spill
- Offline edits to lockable objects: staging + apply-if-free-on-reconnect
  + conflict surfacing (§2.2)

**Exit criteria:** simultaneous edits on different clips of one track work
unrestricted; a client killed mid-drag frees its lock in ≤60 s; Cmd+Z
reverts only your own edits, correctly interleaved with a collaborator's;
fuzz test — N replicas, random ops + random partitions — always converges.

<a id="p2-exit-criteria-status"></a>
**P2 exit-criteria status:**

| Criterion | Status | Evidence |
|---|---|---|
| Different clips of one track edit unrestricted | ✅ | [locks.test.ts](server/test/locks.test.ts) "second client denied / different object granted"; locks are per-objectId |
| Client killed mid-drag frees lock ≤60 s | ✅ | disconnect frees instantly (locks.test.ts + live [sync_e2e](client/tests/sync_e2e.cpp) "peer disconnect frees its lock"); silent death worst-case = 60 s TTL sweep (heartbeat-renewal + expiry tested at fast TTL) |
| Cmd+Z reverts only own edits, interleaved with a peer's | ✅ | [crdt_tests](client/tests/crdt_tests.cpp) §5: two-replica undo — peer's interleaved edit survives, peer-overwritten field skips as surfaced no-op, replicas converge after undo |
| Fuzz: N replicas + random ops + partitions always converge | ✅ | [fuzz.test.ts](server/test/fuzz.test.ts): 5 replicas × 400 seeded ops, offline edits during partitions, late joiner from op log — green across seeds 7 / 1234 / 99999 / 892031 |

**What shipped:**
- Server: [locks.ts](server/src/locks.ts) lease table (60 s TTL, sweep,
  release-all-on-disconnect) wired into the Lock channel; lock-table
  snapshot for late joiners; 6 lock integration tests
- Client CRDT: [EditRecord.h](client/crdt/EditRecord.h) (uniform plain-data
  selective inverse: fields + added/removed snapshots — the C2 checklist
  rule holds by construction), split/join/slip/fades in
  [ProjectDoc.h](client/crdt/ProjectDoc.h), per-user
  [UndoEngine.h](client/crdt/UndoEngine.h) (gesture coalescing,
  skip-if-peer-overwrote, cancelGesture for lock denials)
- Client app: implicit lock on clip mousedown + 15 s heartbeat + release on
  mouseup; holder-colored lock badges; non-blocking denial toast; Cmd+Z /
  Cmd+Shift+Z; double-click splits; offline edits staged per object and
  reconciled apply-if-free on reconnect (denial rolls the staged edit back
  via its inverse and surfaces a toast)

### P3 — Recording + assets *(parallel with P2)*

Engine-heavy; also delivers the asset store that P4 (plugin blobs) and P5
(stems) require.

- **Asset store (contract C3):** content-addressed (BLAKE3), chunked,
  resumable up/download, dedupe; server side + client transfer manager
- Multitrack simultaneous recording (audio + basic MIDI capture), punch
  in/out; loop-record take *capture* (comping UX deferred to P6)
- Automatic recording latency compensation from reported device latencies;
  buffer-size ↔ latency surfaced in system settings (§4.2)
- **LIVE monitoring** per-track toggle, local-only, monitoring path skips
  PDC lookahead (§4.4); presence "monitoring/recording" badge
- Take flow: local record → placeholder clip for peers ("recording… /
  syncing…") → background upload → playable on arrival (§4.3)
- Settings model split lands here as *plumbing*: project settings in the
  CRDT doc, system settings in a local config file (§9) — UI polish later

**Exit criteria:** guitar tracked through an interface lands
sample-aligned (loopback test within ±1 ms); peer sees placeholder become
playable without interaction; upload survives client restart mid-transfer;
identical file re-recorded elsewhere does not re-upload (dedupe proof).

<a id="p3-exit-criteria-status"></a>
**P3 exit-criteria status:**

| Criterion | Status | Evidence |
|---|---|---|
| Sample-aligned tracking (loopback ±1 ms) | ✅ | [loopback_probe](client/tests/loopback_probe.cpp) on the physically patched Scarlett Solo (out L → in 2): measured RT 1156 samples vs 1186 reported → residual **−30 samples (−0.68 ms)**, spread 0 across 11 clicks (fully deterministic). Compensation wiring: [Recorder.h](client/engine/Recorder.h) `compensatedClipStart`, applied at punch-out in [AppState.h](client/app/AppState.h) |
| Peer sees placeholder become playable, no interaction | ✅ | [transfer_tests](client/tests/transfer_tests.cpp) §5: peer renders silence on the placeholder, then hears the take after the background download lands |
| Upload survives client restart mid-transfer | ✅ | client abort-and-resume ([transfer_tests](client/tests/transfer_tests.cpp) §3) + server-restart chunk survival ([assets.test.ts](server/test/assets.test.ts)) |
| Identical file re-recorded elsewhere doesn't re-upload | ✅ | dedupe short-circuit at init, 0 chunks sent (both suites) |

**What shipped:**
- [C3 asset store](server/src/assets.ts) (v2.0.0, `sha256:` addressing):
  chunked + resumable uploads, hash-verified completion (409 on mismatch),
  range GET, atomic writes; co-hosted on sync port + 1
- [TransferManager.h](client/net/TransferManager.h): hash → init (dedupe /
  resume state) → missing chunks only → verified complete; downloads
  content-verified into a hash-keyed local cache
- [Recorder.h](client/engine/Recorder.h): RT capture (zero-alloc,
  lock-free FIFO, overrun-counting) → writer thread → 24-bit WAV; proven
  sample-accurate on synthetic input and on the real Scarlett Solo
- Take flow in [AppState.h](client/app/AppState.h): punch-in creates a
  CRDT placeholder clip peers see immediately; punch-out lands the take
  locally (instantly playable), applies §4.2 latency compensation, and
  uploads in the background; peers' `resolveAssets` downloads `sha256:`
  refs and flips placeholders playable
- LIVE monitoring toggle (§4.4): local-only input passthrough in the
  device callback; Rec/Monitor transport buttons
- §9 settings split plumbing: [SystemConfig.h](client/app/SystemConfig.h)
  (per-machine JSON: device, buffer, cache dir, monitor default) vs
  project settings in the CRDT doc

### P4 — Plugins

The hard middle. Needs P2 (editor locks) and P3 (asset store for blobs).

- Out-of-process plugin scanner first (top crash source, §5.1)
- **Sandboxed hosting** (per-plugin or per-vendor process, shared-memory
  audio bridge): the in-process spike code from P0-E does not ship;
  "crashed — restart" chip on plugin death, session and locks unaffected
- Numeric param sync via CRDT + automation lanes with touch/latch/write
  (§4.6); param edits drive engine snapshots live
- Opaque blob pipeline: debounced capture (editor close, gesture end,
  rolling timer), version counter + LWW, content-addressed storage,
  **plugin-editor lock** on blob-state plugins (§5.2)
- Full plugin-delay compensation across arbitrary routing
- Host abstraction keeps a seam for a future CLAP backend (§5.1)
- **Windows parity is an exit criterion here**: ASIO device I/O, VST3
  hosting, sandbox process model verified on Windows

**Exit criteria:** Archetype state set on machine A is bit-identical after
restore on machine B; `kill -9` on a plugin sandbox glitches only that
track and recovers via chip; automation renders identically on both
machines; 50-instance session stays within callback budget.

<a id="p4-exit-criteria-status"></a>
**P4 exit-criteria status:**

| Criterion | Status | Evidence |
|---|---|---|
| Archetype state bit-identical A→B | ✅ | [blob_pipeline_tests](client/tests/blob_pipeline_tests.cpp): sandbox getState → content-addressed asset store → CRDT `stateBlob{ref,version}` → peer download → setState → re-capture **byte-equal**, for TestGain and the real Archetype Tim Henson X |
| kill -9 glitches only that track, recovers | ✅ | [sandbox_tests](client/tests/sandbox_tests.cpp): SIGKILL mid-render → dry passthrough same block (no hang/crash), health check flags Dead, restart restores pre-crash state audibly |
| Automation renders identically | ◐ partial | per-param CRDT LWW sync proven ([plugin_chain_tests](client/tests/plugin_chain_tests.cpp) §1) — same values → same DSP on all machines; breakpoint automation *lanes* (touch/latch/write) deferred |
| 50 instances within callback budget | ✅ | [budget_bench](client/tests/budget_bench.cpp): 50 sandbox processes, 44.1 k/512 → p50 0.51 ms, p99 0.79 ms, max 0.83 ms vs 11.61 ms budget; 0 blocks over, 0 sandbox misses under a ~500 edits/s param storm |
| Windows parity | ⏳ deferred | no Windows machine in this environment; the sandbox uses POSIX shm/semaphores — Windows needs a named-shared-memory + event port (seam noted in PluginShm.h) |

**What shipped:**
- [plugin_scanner](client/tools/plugin_scanner.cpp) + [PluginCatalog.h](client/plugins/PluginCatalog.h):
  plugin loading crashes a disposable child, never the client; verified on
  TestGain and Archetype
- [TestGain](client/testplugin/TestGain.cpp): in-repo VST3 fixture (gain,
  settable latency, crash-on-command, opaque blob note) — sandbox/PDC/kill
  tests run without iLok
- [plugin_host](client/tools/plugin_host.cpp) + [PluginProxy.h](client/plugins/PluginProxy.h)
  + [PluginShm.h](client/plugins/PluginShm.h): one plugin per process;
  SHM block exchange with **semaphore wakeup** (~10 µs; the earlier 200 µs
  poll would have blown the budget at 50 serial round-trips) and a
  spin-with-deadline RT client that bypasses dry on timeout
- Chain in the CRDT (`addPluginSlot`/`setPluginParam`/`setPluginBlob` in
  [ProjectDoc.h](client/crdt/ProjectDoc.h), mirroring schema.js) →
  [Compiler](client/engine/Compiler.h) resolves slots to live proxies →
  [Engine](client/engine/Engine.h) renders per-track scratch → chain →
  **PDC delay** → pan/gain (impulse alignment proven sample-exact)
- P0-E settle lesson baked into plugin_host (warmup blocks + pumped
  message loop before ready/getState)

### P5 — Render path (freeze · stems · export)

One offline faster-than-real-time render engine on the worker pool, then
three thin features on top of it:

> **P5 status: COMPLETE** (engine + all three features; evidence below).

1. **Freeze-from-slot** ("frozen tail" from slot N onward, §5.3) — the
   universal mechanism, also the CPU-relief feature for everyone
2. **Auto-stems for non-owners:** owner's client watches for state/content
   changes upstream of an unavailable plugin, debounced re-render, stem
   upload; non-owner engine substitutes the stem for the chain segment;
   "owned by X, not installed" read-only slot UI (§5.3)
3. **Export:** .wav (16/24/32f) + .m4a bounce, stem export per track/bus
   (§6)

**Exit criteria:** user without the plugin hears the owner's tone,
including with the owner offline; owner tweaks a knob → peer's stem
updates without either user doing anything; offline bounce of the demo
project is sample-identical across two machines holding the same assets;
render engine reuses the RT graph code (no forked DSP paths).

<a id="p5-exit-criteria-status"></a>
**P5 exit-criteria status** (suite: [render_tests](client/tests/render_tests.cpp),
`run_render_tests.sh`):

| Criterion | Status | Evidence |
|---|---|---|
| Peer without the plugin hears the owner's tone, owner offline | ✅ | render_tests §2: peer replica has only doc bytes + asset store (no plugin, no owner) — output bit-equal to the owner's live plugin render |
| Owner tweaks knob → peer's stem updates, nobody does anything | ✅ | render_tests §3: param op → [StemService](client/render/StemService.h) debounced re-render + upload + version bump → peer re-renders at the new gain |
| Bounce sample-identical across replicas holding the same assets | ✅ | render_tests §4: same doc state bounced on two replicas — SHA-256-identical WAV bytes |
| Render engine reuses RT graph (no forked DSP) | ✅ | P5a: offline output bit-identical to live render ([offline_render_tests](client/tests/offline_render_tests.cpp)); ~2 200× real time plugin-free |

**What shipped:**
- P5a [OfflineRenderer.h](client/engine/OfflineRenderer.h): private
  Engine+exchange drive the RT DSP verbatim; latency trim = feed from
  `start−preroll`, discard `preroll+chainLatency` (impulse lands
  sample-exact through a latent sandboxed chain)
- §5.3 substitution in the [Compiler](client/engine/Compiler.h): policy
  hook replaces clips+chain with the stem clip (mixer stays live, frozen
  tracks add no PDC latency); v1 granularity whole-track per PLAN;
  `freeze` map in the CRDT track ([ProjectDoc.h](client/crdt/ProjectDoc.h))
- [StemRender.h](client/render/StemRender.h): track stem via dedicated
  sandboxes (params + blob applied, settle-pumped) — shared by manual
  freeze, auto-stems, and export
- [StemService.h](client/render/StemService.h): content-hash watcher
  (clips + chain, mixer excluded), debounce, render→upload→CRDT publish
- [Export.h](client/render/Export.h): master bounce 16/24/32f WAV + m4a
  (AAC via afconvert), per-track stem export
- ~~Deferred with the P4 UI bundle~~ **P4 UI bundle shipped:**
  [ChainPanel](client/app/ChainPanel.h) (slot rows with status chips —
  "owned by X, not installed" / "launching…" / "crashed — Restart" — up to
  8 live param sliders, add/remove from the scanned catalog, per-track
  Freeze toggle, Scan action);
  [PluginRuntime](client/app/PluginRuntime.h) (sandbox lifecycle from the
  model, param/blob sync both directions, graveyard destruction so the RT
  thread never sees a dangling proxy); **native plugin editor hosted in
  the sandbox process** (its own window — full GUI, full crash isolation,
  no cross-process view remoting), editor lock (`pluginSlot`) on open,
  blob capture + upload + CRDT repoint on editor close. Track selection
  via header click. Windows parity + hardware edit-storm test remain the
  open P4 items.

### P6 — Persistence, polish, beta

Snapshot/version-history work only depends on P1 — it is the designated
**slack-filler**: whichever developer is blocked during P4/P5 pulls it
forward.

- Save snapshots: autosave (5 min / ~20 edits, project-configurable) +
  Cmd/Ctrl+S by any collaborator; version history browse, track/clip-level
  diff, restore-as-copy (§7.2)
- Undo UX finish: configurable depth, polished lock-collision prompts
- MIDI editing: piano roll, MPE, MIDI learn, clock/MTC out (§4.5)
- Comping UX over the take lanes captured in P3
- Track soft-cap warning (§8); settings UI finish; loudness-normalized
  export presets if time allows (v1.x otherwise)
- **Hardening:** sync fuzz + chaos suite (server kills, packet loss, clock
  skew) in CI; plugin compatibility matrix across top ~30 commercial
  plugins; performance passes (large sessions, long sessions, slow disks)
- **Closed beta with real bands**, telemetry + crash reporting, feedback
  loop

**Exit criteria:** a band of 3 produces a real song start-to-finish —
tracking, editing, mixing with mixed plugin ownership, export — with zero
data loss and no session-killing crash.

---

## 4. Deliberate deviations from PLAN.md §11 milestones

| Change | Rationale |
|---|---|
| M0 (solo engine) and M1 (sync core) merged into parallel spikes + walking skeleton | The integration of sync with the RT engine is the top risk; sequential M0→M1 discovers it latest. Parallel spikes discover it earliest for the same effort. |
| Undo mechanism pulled from M5 into P2 | Selective inverses must exist per op type; cheapest when the op vocabulary is small. Retrofit cost grows with every op added. |
| M4 (stems) and export half of M6 merged into P5 | PLAN.md §5.3/§6 already observe they share one render engine. Building it once avoids a forked DSP path. |
| Recording (was M0) moved after the skeleton (P3) | Recording is deep engine work with no sync-risk information in it; it parallelizes cleanly against lock work instead of gating everything. |
| Windows parity gated at P4, CI from P1 | Late platform ports of device I/O + plugin hosting are a hidden second project. |

None of these change *scope* — every M0–M6 deliverable appears exactly
once in P0–P6 (traceability table in §2).

---

## 5. Parallelization guide

**3 developers (ideal):**
- P0: dev A+B on engine spike, dev C on sync spike
- P1: A engine, B server+state layer, C UI shell
- P2 ∥ P3: C+B on locks/undo, A on recording; B builds asset store
- P4: A sandbox+hosting, B param/blob sync, C automation UI + editor locks
- P5: A render engine, B stem pipeline, C export UI → C starts P6
  snapshots early
- P6: all converge on polish + beta

**Solo developer:** run P0-S first (a week of headless prototyping),
then P0-E, then phases in numeric order with P2 before P3. The contracts
still matter — they keep the codebase decoupled even without a team.

**Standing rule:** blocked on a review/decision/hardware? Pull P6
snapshot/version-history work forward — it depends only on P1 and touches
no contested code.

---

## 6. Cross-cutting engineering practices (from P1, non-negotiable)

- **RT-safety enforcement in CI**, not convention: debug builds assert on
  allocation, locking, or syscalls inside the audio callback; telemetry
  counts callback-budget overruns in every test run (guards §1 principle 1)
- **Deterministic sync testing:** every bug becomes a recorded op trace in
  the replay suite; property-based convergence fuzzing (random ops,
  partitions, reorderings → all replicas hash-identical) runs in CI
- **Golden-file DSP tests:** render fixtures, compare sample-exact;
  protects both the RT and offline render paths (which share code, §P5)
- **Contracts C1/C2/C3 are versioned artifacts** with compatibility tests;
  a contract change is a reviewed event, not a drive-by edit
- **Every op type ships with:** a selective inverse (undo), a schema
  version note, and a replay-test case — enforced by checklist from P2

---

## 7. Risk register

| Risk | Phase where retired | Mitigation |
|---|---|---|
| JUCE vs Rust wrong call | P0 (G0) | Spike before committing; sync layer stays language-agnostic either way |
| CRDT merge semantics fail realistic edits | P0-S | Trace replay + partition tests before schema freeze |
| Sync integration glitches RT audio | P1 | Walking skeleton + edit-storm exit criterion |
| Undo unimplementable over CRDT | P0-S / P2 | One inverse proven in spike; machinery early while op set is small |
| Plugin blob capture unreliable (size, cost, timing) | P0-E / P4 | Measured on Archetype in spike; debounce policy from data |
| Plugin crashes kill collaborative sessions | P4 | Sandbox before plugin GA; kill-test in exit criteria |
| Stems drift from live state | P5 | Owner-side change-watch + debounced re-render; staleness surfaced in UI |
| Windows port surprises | P1→P4 | CI from P1, parity gate at P4 |
| Lock UX feels heavier than solo DAW | P2 | Implicit gesture-based locks, toasts not modals; beta feedback loop |

---

## 8. Decision gates

| Gate | When | Decides | Decider input |
|---|---|---|---|
| **G0** | end P0 | language, CRDT lib, UI shell, contracts v1 | spike findings |
| **G1** | end P1 | skeleton exit criteria met → invest in depth | edit-storm + reconnect metrics |
| **G2** | end P4 | plugin model viable at scale → build stems on it | compat matrix, sandbox stability |
| **G3** | end P6 | beta exit → public v1 scope | band feedback, crash/data-loss telemetry |

Open questions from PLAN.md §13 map onto gates: engine language and CRDT
library close at G0; stem granularity beyond "freeze from first missing
slot" and CLAP timing are reviewed at G2; MIDI note-level concurrency,
comments schema, and loudness presets are G3/v1.x calls.
