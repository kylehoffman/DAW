# P0-E Engine Spike — Findings

JUCE 8.0.8 console host ([src/main.cpp](src/main.cpp), CMake + FetchContent).
Three tests: the §2.1 snapshot-swap RT pattern, Core Audio device layer, and
VST3 hosting of **Archetype Tim Henson X 1.0.1** (the named §5.2 test
target, iLok-licensed). Build `cmake -B build && cmake --build build`;
run `./build/engine_spike_artefacts/Release/engine_spike`. All checks pass.

## Verdict

**JUCE is viable — recommend closing the G0 engine-language decision as
C++/JUCE.** Plugin hosting, the un-shortcuttable risk, works against the
real commercial target on the first try: instance load, param enumeration,
full state round-trip, and DSP inside RT budget, with the iLok license
honored inside our own host process.

## Measured (M-series MacBook Air, Release build)

| Metric | Result |
|---|---|
| Snapshot swap: 200k publishes | ~130–140 ms; **zero torn reads**, versions monotonic on RT side (stable across re-runs) |
| RT-side read+verify of a 512-param snapshot | 6–27 µs worst case across runs (scheduler jitter on a non-RT-prioritized thread; ~0.06–0.25% of a 10.7 ms callback budget) |
| VST3 bundle scan (cold) | ~1.2–1.5 s — justifies out-of-process scanner + cached KnownPluginList (§5.1) |
| Instance creation | **36 ms** (iLok check included) |
| Exposed numeric params | **2,249** |
| `getState` blob | **7.4 KB**, captured in **0.3 ms** (stable across repeats) |
| `setState` restore | 3.8 ms |
| `processBlock` @ 512 samples / 48 kHz | 0.42 ms avg = **~4% of RT budget** |
| Reported plugin latency | 68 samples (feeds PDC) |

## Key findings

1. **The hybrid state model (§5.2) is confirmed necessary and cheap.**
   The plugin exposes 2,249 numeric params *and* a state blob; the blob
   changes when params change (params ⊂ blob, as PLAN.md assumed). At
   7.4 KB / 0.3 ms, blob capture is far cheaper than feared — the §5.2
   debounce policy can be generous (capture on gesture end is nearly
   free; even per-second rolling capture would be fine).
2. **VST3 host/processor split has a real synchronization gotcha.** Host
   param edits land on the plugin's *edit controller*; they reach the
   *processor* (whose state `getState` serializes) only via queued
   parameter changes applied during `processBlock`, and `setState`
   restores propagate back to controller values asynchronously via the
   message thread. Naive capture-after-edit reads a **stale blob** (we
   hit this: blob unchanged, round-trip "failed" until we pumped audio +
   message loop). **Design consequence for P4:** blob capture must be
   sequenced after processor sync (pump or wait one processed block), and
   param reads after `setState` must wait for controller settle. This is
   exactly the kind of landmine the spike exists to find.
3. **iLok licensing survives third-party hosting.** Load succeeded in a
   plain console process with no entitlements — good signal for the P4
   sandbox-process model, though the sandboxed child will need the same
   user session; verify again when sandboxing lands.
4. **Snapshot-swap pattern validated.** Atomic pointer publication showed
   zero torn reads and monotonic versions across 200k swaps under a
   tight-loop reader — the §2.1 architecture is sound; the real engine
   adds the lock-free retirement queue (spike used a graveyard).
5. **Plugin scan is slow (≥1.2 s for one bundle)** — with a typical
   plugin folder this is minutes. Out-of-process scanner with a persisted
   plugin list is mandatory, as §5.1 already requires.

## Caveats / not yet covered

- Latency numbers came from AirPods (24 kHz, ~81 ms declared round-trip —
  Bluetooth, as expected, is unusable for tracking). **Re-run the device
  report with a real interface connected** to get meaningful
  input-latency data for §4.2; the measurement plumbing is in place.
- AU hosting compiled in but only VST3 exercised; AU is a P4 concern.
- No live audio out / recording in this spike — P1/P3 scope.
- `setValue` from the message thread is fine for a spike; the product
  drives params via the engine snapshot + gesture system.
