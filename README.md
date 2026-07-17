# Collaborative DAW

A native, real-time collaborative Digital Audio Workstation — think
"Google Docs for the session file, a native DAW for the sound." Multiple
people edit the same project live (tracks, clips, mixer, plugin chains,
MIDI), each on their own machine, each with their own local audio engine.
Nobody's audio is streamed to anyone else; what's shared is the *session
state*, synced with a CRDT so edits never conflict and never get lost.

Built with C++/JUCE (audio engine + UI) and a small Node.js relay server
(sync, asset storage, save history).

## What's here

- **Live collaborative editing** — tracks, clips, mixer, plugin chains, and
  MIDI all sync in real time between everyone in a project, powered by
  [Yjs](https://github.com/yjs/yjs)/[yrs](https://github.com/y-crdt/y-crdt)
  CRDTs. Edits merge automatically; nothing is lost if someone disconnects.
- **Per-user undo** — Cmd+Z only ever undoes *your own* edits, Google-Docs
  style, even when interleaved with a collaborator's.
- **Soft locking** — dragging a clip or opening a plugin editor claims a
  short server-authoritative lease so two people can't clobber the same
  thing at once; everyone sees who's editing what.
- **A real audio engine** — RT-safe (lock-free, zero-allocation) playback
  graph with tracks, buses, sends/returns, per-track mute/solo, insert
  chains, and sample-accurate MIDI.
- **Sandboxed plugin hosting** — your own VST3/AU plugins run in an
  isolated child process per instance; a crashed plugin takes down only
  its own track, never your session, and a "restart" chip brings it back
  with its state intact.
- **Cross-user plugin ownership** — if you use a plugin a bandmate doesn't
  have installed, they still hear it: your client renders a stem and they
  play that back instead of the plugin.
- **Recording** — multi-track record-arm, live input monitoring through a
  track's plugin chain, automatic device-latency compensation.
- **Offline bounce/export** — a faster-than-real-time render engine
  (bit-identical to live playback) powers freeze, WAV/M4A export, and
  per-track stems.
- **Save history** — autosave, manual save (Cmd+S), a browsable version
  history with diffs, and restore-as-copy.
- **Standard DAW UX** — bars/beats ruler with snap-to-grid, waveform
  display, a full mixer with channel strips and metering, track headers
  with color/mute/solo/arm, and a piano roll for MIDI.

For the full design rationale, see [`PLAN.md`](PLAN.md) (product/engineering
spec) and [`DEVELOPMENT.md`](DEVELOPMENT.md) (phased build log and current
status).

## Platform support

**macOS only, right now.** The project was scoped for Mac + Windows, but
Windows support was deliberately deferred — there's no Windows dev machine
in the loop yet, so it hasn't been ported or tested there. Everything below
is Mac-specific. (Linux isn't in scope yet either.)

---

## Prerequisites

Install these before building:

| Tool | Why | Install |
|---|---|---|
| **Xcode Command Line Tools** | C++ compiler, macOS SDKs | `xcode-select --install` |
| **CMake** ≥ 3.22 | builds the C++ client | `brew install cmake` |
| **Rust** (stable) | builds the CRDT library (`yrs`) the client links against | `curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs \| sh`, or `brew install rust` |
| **Node.js** ≥ 20 | runs the sync/asset server | `brew install node` |
| **Git** | you already have this if you cloned the repo | — |

Verify:
```sh
clang --version
cmake --version
rustc --version
node --version
```

## 1. Clone the repo (with submodules)

The C++ client depends on a vendored copy of `y-crdt` (the Rust CRDT
library), pinned as a git submodule. If you haven't cloned yet:

```sh
git clone --recurse-submodules https://github.com/kylehoffman/DAW.git
cd DAW
```

Already cloned without `--recurse-submodules`? Pull it in now:
```sh
git submodule update --init --recursive
```

## 2. Build the CRDT library (yrs)

```sh
cd client/vendor/y-crdt
cargo build --release -p yffi
cd ../../..
```

This produces `client/vendor/y-crdt/target/release/libyrs.a`, which the
client's CMake build links against. You only need to do this once (or
again if you update the submodule).

## 3. Install the server's dependencies

```sh
cd server
npm install
cd ..
```

## 4. Build the client

```sh
cd client
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(sysctl -n hw.ncpu)
cd ..
```

This is a JUCE project, so **the first configure step downloads JUCE
itself** via CMake's `FetchContent` — expect the first `cmake -B build` to
take a few minutes on a fresh clone. Subsequent builds are much faster.

The build produces many targets (the full test suite plus the app itself).
The one you want to run is `daw_client`. On success, the app bundle is at:
```
client/build/daw_client_artefacts/Release/DAW P1.app
```

(The product name is still "DAW P1" from early development — cosmetic,
harmless, will get a real name eventually.)

## 5. Run it

**Start the sync server** (in one terminal — this is the always-on relay
that holds the shared project state; see [`docs/DEPLOY.md`](docs/DEPLOY.md)
if you want to run it on a separate always-on machine instead of your own):
```sh
cd server
node --import tsx src/server.ts 8765 ./data
```
This starts the CRDT relay on port 8765 and the asset store on port 8766,
storing everything under `server/data/`.

**Launch the client** (in another terminal, or double-click the app):
```sh
"client/build/daw_client_artefacts/Release/DAW P1.app/Contents/MacOS/DAW P1" \
  <your-name> 127.0.0.1 8765 <project-name>
```
- `<your-name>` — your display name (also colors your cursor for others)
- `127.0.0.1 8765` — host and port of the sync server (defaults to this if
  omitted)
- `<project-name>` — the shared project ID; anyone who connects with the
  same project name joins the same session

To collaborate with someone else on the same machine, launch a second copy
with a different name but the **same** project name. To collaborate across
machines, point everyone at a server address reachable from both — see
[`docs/DEPLOY.md`](docs/DEPLOY.md) for setting up an always-on server other
people can connect to over the internet (via Tailscale).

On first launch, macOS will prompt for **microphone access** (needed for
recording) — allow it if you plan to record.

### Keyboard shortcuts

Space = play/stop, double-tap = return to start · Cmd+Z / Cmd+Shift+Z = undo/redo
· Cmd+S = save · Cmd+C/X/V/D = copy/cut/paste/duplicate clip · Cmd+E = split at
playhead · R = record-arm selected track · X = toggle mixer · Cmd+4 = toggle snap
· Alt while dragging = bypass snap.

## Running the test suite

The project has extensive automated tests at every layer — engine
RT-safety, CRDT convergence, sandboxed plugin hosting, sync-server fuzzing,
and more. To run the core suites after building:

```sh
cd client
./build/engine_tests_artefacts/Release/engine_tests
./build/crdt_tests_artefacts/Release/crdt_tests /tmp/crdt-test-scratch
./build/recording_tests_artefacts/Release/recording_tests
cd ../server
node --import tsx --test test/integration.test.ts test/locks.test.ts \
  test/fuzz.test.ts test/assets.test.ts test/versions.test.ts test/chaos.test.ts
```

See [`.github/workflows/ci.yml`](.github/workflows/ci.yml) for the full
list of test binaries and orchestrated (server-dependent) test scripts
under `client/tests/run_*.sh`.

## Troubleshooting

- **`libyrs.a not found` during CMake configure** — you skipped step 2;
  run the `cargo build --release -p yffi` command above.
- **Submodule directory is empty** — run
  `git submodule update --init --recursive`.
- **First `cmake -B build` hangs or is slow** — it's downloading JUCE over
  git; it's not stuck, just slow on a poor connection. Subsequent
  configures reuse the cached checkout.
- **No sound / plugins won't load** — sandboxed plugins run in a separate
  helper process (`plugin_host`); make sure it built successfully as part
  of the client build (`client/build/plugin_host_artefacts/`).
- **Can't connect to the server** — confirm the server terminal shows
  `sync server on :8765, assets on :8766` and that the host/port passed to
  the client match.

## Project layout

```
client/          C++/JUCE app: audio engine, CRDT state layer, UI, plugin
                 sandboxing, offline render, tests
server/          Node.js/TypeScript sync relay, asset store, save/version
                 history
docs/            Deployment runbook, UX design docs, wire-protocol contracts
spikes/          Early de-risking prototypes (P0) — not part of the app
PLAN.md          Product & engineering specification
DEVELOPMENT.md   Phased build log and current status
```
