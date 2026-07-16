# UX/UI Overhaul Plan — reaching "standard DAW" conventions

> **Status: U1–U5 ALL COMPLETE.** U1 (timebase/ruler/grid/snap/zoom/
> waveforms/shortcuts), U2 (full track headers, multi-track record-arm,
> presence badges), U3 (mixer strips + RT metering + master fader),
> U4 (buses/sends/returns with graph PDC, C2 1.1.0), U5 (MIDI: instrument
> tracks, note CRDT with selective inverses, SHM MIDI lane through the
> sandbox, TestSynth fixture, piano roll with velocity lane / quantize-
> with-strength / scale highlighting / fold, C2 1.2.0).
> Deferred within U5 (v1.x): CC lanes, MPE, groove/humanize templates,
> live MIDI keyboard input, clock/MTC out.

**Source:** [DAWdesign.md](../DAWdesign.md) research + gap analysis against the
current app. **Scope decisions (agreed):** visual/UX baseline first; mixer
ships as strips over the existing engine, buses/sends follow as their own
engine phase; MIDI is in scope but last; header avatars/editing badges ride
along; stock plugins and video chat are explicitly out.

**Ordering principle:** each stage is independently shippable and testable
with the band. U1 changes how time *works* (everything else hangs off it),
U2 changes what users *touch most* (headers), U3–U4 add the mixer in two
bites, U5 is MIDI.

---

## U1 — Timebase, grid, and editor foundations

The whole timeline is currently raw samples with a hardcoded zoom. This
stage makes time musical.

1. **Tempo mapping** — one conversion layer (samples ↔ beats/bars) driven by
   the existing `tempo` project setting (`ProjectDoc::settingsVar`). Single
   tempo for now; tempo-change markers are out of scope (doc §3 lists them,
   but single-tempo covers the band use case).
2. **Ruler component** — bars.beats ruler above the tracks; click = seek,
   drag = scrub; toggle bars/beats ↔ min:sec display. Loop brace drawn in
   the ruler (loop region already exists in the model — `loopEnabled/Start/
   End` — with NO UI today); drag brace edges to set, Cmd+L sets loop to
   selection.
3. **Grid + snap** — zoom-adaptive grid lines in the arrangement; snap ON by
   default for clip move/trim/split/paste; **Alt bypasses snap while
   dragging** (universal convention); Cmd+4 toggles snap. Snap targets: grid,
   other clips' edges (doc §3).
4. **Zoom** — Cmd+scroll horizontal zoom centered on the pointer; `+`/`-`
   keys; Z = zoom to selection; an overview strip (whole-project minimap,
   click/drag to navigate) across the top of the arrangement.
5. **Waveforms in clips** — per-asset peak cache (min/max pairs at a few
   resolutions, computed once on load in SampleCache), drawn symmetrically
   around the center line in the clip, tinted by track color. Placeholder
   clips keep the "syncing…" look.
6. **Shortcut pass (verbatim per doc §5)** — Cmd+C/X/V (clipboard ops exist,
   right-click-only today), Cmd+D duplicate, **Cmd+E split at playhead**
   (splitClip exists), Return = return-to-zero, Shift+Space = continue from
   stop point, Cmd+L loop selection. Selection model: click selects a clip
   (visible outline), rubber-band select later (U2 stretch).

**Existing primitives reused:** splitClip/joinClips/EditRecords, clipboard
vars, loop fields in Snapshot/ProjectModel, SampleCache buffers.

## U2 — Track headers + arrangement chrome (incl. collab badges)

The header today is an ID string and an "M" chip. Target: the doc §2
universal set.

1. **CRDT schema additions** (all LWW fields, trivial sync): track `name`
   already exists (unused in UI), add `color` (hex string), `mute` (bool),
   `solo` (bool) into the mixer map. Local-only (never synced): record-arm,
   input monitor (stays §4.4-local).
2. **Header redesign** — track name (double-click renames), color swatch
   (palette popover; color propagates to clips/waveforms and later mixer
   strips), **M / S / R / monitor** buttons with standard colors (solo
   grays other tracks' lanes), small volume slider + pan knob wired to the
   existing `setMixer` op, undoable via EditRecords.
3. **Mute/Solo in the engine** — TrackNode gains `mute`; compiler resolves
   solo logic (any solo ⇒ non-soloed tracks compile muted). Small,
   snapshot-shaped like `monitor` was.
4. **Record-arm model correction** — R arms the selected track (red);
   Record captures **all armed tracks** (multi-track recording = N mono/
   stereo recorders, one clip per armed track); input monitor becomes
   per-track non-exclusive (engine already supports per-track monitor
   flags). Replaces the nonstandard record-to-selected behavior.
5. **Track drag-reorder** — vertical drag on headers rewrites `ord`
   (fractional-index machinery already exists and is convergence-safe).
6. **Presence on headers (§10 ride-along)** — small colored avatar chip on
   a track header when a peer's cursor/lock is on that track ("X is
   editing here"); tooltip with userId. Builds on existing presence +
   lock tables; no new protocol.
7. **Add-track menu** — "+ Track" offers Audio now (Instrument appears in
   U5); delete gets a confirm when the track has clips.

## U3 — Mixer panel (strips over the existing engine)

1. **RT metering plumbing** — engine writes per-track + master peak into a
   preallocated atomic array (snapshot-indexed); UI decays them. No locks,
   no allocation; same pattern as transport position.
2. **Mixer view** — docked bottom panel toggled with **X**: one channel
   strip per track (color/name → insert chain summary (click opens
   ChainPanel) → pan knob → fader with meter → M/S) + a master strip
   (masterGainDb exists in the model, currently UI-less). Strip order
   follows track order; selection syncs both ways.
3. Fader/pan/M/S here are the *same ops* as the header controls — one
   code path (AppState), two surfaces.

## U4 — Buses, sends, returns (the engine phase)

Doc §4 signal flow, standard one-track-one-channel model:

1. **CRDT schema** — track `kind` (audio | bus | return), `output`
   (master | busId), `sends` map (returnId → {level, preFader}). C2 minor
   bump; selective inverses for routing edits.
2. **Engine graph** — compile a topologically-ordered render: tracks →
   buses → master, post-fader send taps mixed into return tracks'
   inputs; PDC extended across the graph (currently linear-only). Snapshot
   shape changes; offline renderer inherits it for free (same DSP path —
   the bit-identical rule from P5a still holds).
3. **UI** — output routing selector + send knobs on strips; return/bus
   strips visually distinct; "Add bus / Add return" in the mixer.
4. **Tests** — graph correctness (send levels, pre/post), PDC alignment
   through a latent bus chain (impulse test like P5a's), fuzz with routing
   ops, offline bounce still bit-identical to live.

## U5 — MIDI (wanted, deliberately last)

Sketch level; gets its own detailed plan when U1–U4 land:

1. MIDI clip type in the CRDT (notes as {pitch, start, len, vel} in a
   Y.Map; same EditRecord pattern), instrument track kind.
2. **Piano roll** per doc §7: pitch-vertical/time-horizontal, draw/select/
   erase/split, velocity lane, quantize with strength, scale highlighting,
   fold, Alt-bypass snap. (CC lanes, MPE, groove templates later.)
3. **Hearing notes** — MIDI events into the sandbox bridge (SHM ring gains
   a MIDI lane; plugin_host feeds processBlock's MidiBuffer), so users'
   own synth VST3s are the instruments (consistent with our no-stock-
   plugins position). Offline render + stems inherit it.

## Cross-cutting (throughout)

- **Theme pass:** consolidate the ad-hoc greys into a small palette
  (background/surface/accent + track colors); keep dark-only for now.
- Every new op keeps the C2 selective-inverse rule; every schema addition
  gets a fuzz op; every engine change re-proves the RT-safety trap and the
  offline bit-identical test.
- Keyboard remapping (doc caveat) deferred; sensible defaults only.

## Sequencing vs. the VM

U1 (or U1+U2) first so the band tests a familiar-feeling app, then the VM
runbook (docs/DEPLOY.md, ready to execute), then U3+. The VM needs no code,
so it can slot anywhere.

## Verification

- Per stage: extend engine/crdt suites (mute/solo compile, snap math,
  peak-cache correctness, metering RT-safety, U4 graph tests); fuzz gains
  the new ops; the live two-client e2e stays green after each stage.
- Manual band test at each stage boundary — the doc's conventions are the
  checklist (space/shortcuts, snap feel, solo behavior, mixer flow).
