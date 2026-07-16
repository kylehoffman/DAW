// C1 engine snapshot (docs/contracts/C1-engine-snapshot.md).
// Immutable after publish, self-contained, readable with zero allocation.
#pragma once

#include <juce_audio_basics/juce_audio_basics.h>
#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

namespace daw::engine
{

// Stable handle to cached, memory-resident (P1) sample data. The snapshot
// holds shared ownership so the buffer outlives every snapshot referencing
// it; the RT thread only ever reads the raw pointer, never copies the
// shared_ptr (C1 invariant 4).
using AudioSource = std::shared_ptr<const juce::AudioBuffer<float>>;

struct FadeSpec
{
    int64_t lengthSamples = 0; // 0 = no fade; linear for P1
};

/** U5: compiled note (timeline-ABSOLUTE samples; clip windowing applied). */
struct NoteEvent
{
    int64_t startSample = 0;
    int64_t endSample = 0;
    uint8_t pitch = 60;
    uint8_t velocity = 100;
};

struct ClipInstance
{
    AudioSource source;        // owned by snapshot (C1 invariant 2)
    int64_t startSample = 0;   // timeline position
    int64_t offset = 0;        // into source
    int64_t length = 0;        // samples on the timeline
    float gain = 1.0f;         // linear
    FadeSpec fadeIn, fadeOut;
    std::vector<NoteEvent> notes; // U5: non-empty = MIDI clip (source null)
};

/** RT-safe processor handle a snapshot can carry (C1 invariant 4: handle
    stays valid for the snapshot's lifetime — the owner, AppState, retires
    proxies only after no live snapshot references them). Implemented by
    plugins::PluginProxy; the engine never includes plugin machinery. */
/** U5: one MIDI event handed to an instrument processor. */
struct RtMidiEvent
{
    int sampleOffset = 0;  // within the current block
    uint8_t status = 0;    // 0x90 note-on, 0x80 note-off, 0xB0 CC (all-notes-off)
    uint8_t data1 = 0, data2 = 0;
};

struct RtProcessor
{
    virtual ~RtProcessor() = default;
    virtual void process(float* const* channels, int numChannels, int numSamples) = 0;
    /** U5 instruments: process with MIDI input. Default ignores the events
        (plain effects); PluginProxy forwards them over the SHM bridge. */
    virtual void processMidi(float* const* channels, int numChannels, int numSamples,
                             const RtMidiEvent*, int /*numEvents*/)
    {
        process(channels, numChannels, numSamples);
    }
};

/** U4: compiled send tap. Indices refer to snapshot track order, which the
    compiler guarantees is topological (senders before receivers). */
struct SendTap
{
    int returnIndex = -1;  // snapshot index of the receiving return track
    float level = 1.0f;    // linear
    bool preFader = false; // pre = post-chain, pre-gain/pan tap
};

struct TrackNode
{
    float gain = 1.0f;         // linear
    float pan = 0.0f;          // -1..+1, equal-power
    std::vector<ClipInstance> clips; // sorted by startSample at compile time
    std::vector<RtProcessor*> chain; // insert chain, chain order
    int64_t delayComp = 0;     // PDC: post-chain delay aligning this track's
                               // output with its summing point's other inputs
    bool monitor = false;      // §4.4 LIVE monitor: live input feeds this
                               // track's chain; PDC skipped (local-only)
    // U4 routing graph (compiled to indices; topological by construction)
    int kind = 0;              // 0 = audio, 1 = bus, 2 = return
    int outputIndex = -1;      // -1 = master, else snapshot index of a bus
    std::vector<SendTap> sends;
};

// Lifetime accounting (reclamation tests + leak telemetry). Construction and
// deletion happen only on the message thread, so relaxed atomics suffice.
struct SnapshotCounters
{
    static inline std::atomic<int64_t> live { 0 };
};

struct Snapshot
{
    Snapshot() { SnapshotCounters::live.fetch_add(1, std::memory_order_relaxed); }
    ~Snapshot() { SnapshotCounters::live.fetch_sub(1, std::memory_order_relaxed); }
    Snapshot(const Snapshot&) = delete;
    Snapshot& operator=(const Snapshot&) = delete;

    uint64_t version = 0;
    double sampleRate = 48000.0;
    float masterGain = 1.0f;
    std::vector<TrackNode> tracks;

    // loop region (transport structure is project state; play/stop is local)
    bool loopEnabled = false;
    int64_t loopStart = 0, loopEnd = 0;
};

} // namespace daw::engine
