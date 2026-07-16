// Message-thread project model: the mutable, editable representation the
// state layer maintains (fed from the CRDT replica in the full client) and
// the snapshot compiler consumes. Plain data — no Yjs types leak past the
// state layer (C1 invariant 2).
#pragma once

#include "Snapshot.h"
#include <map>
#include <string>
#include <vector>

namespace daw::engine
{

/** U5 MIDI note. Times are SAMPLES relative to the clip start (single-tempo
    v1: musical positions come from Timebase conversion at the edges). */
struct NoteModel
{
    std::string id;
    int pitch = 60;        // MIDI 0..127
    int64_t start = 0;     // clip-relative samples
    int64_t length = 0;
    int velocity = 100;    // 1..127
};

struct ClipModel
{
    std::string id;
    std::string assetRef;   // content hash (C3); resolved via SampleCache
    int64_t start = 0;      // timeline samples
    int64_t offset = 0;
    int64_t length = 0;
    float gainDb = 0.0f;
    int64_t fadeInSamples = 0, fadeOutSamples = 0;
    bool isMidi = false;            // U5: MIDI clip (assetRef empty)
    std::vector<NoteModel> notes;   // sorted (start, id) by toModel
};

struct PluginSlotModel
{
    std::string id;
    double ord = 0.0;              // chain position (fractional index, C2)
    std::string name;              // from ident JSON
    std::string ownerUserId;       // who inserted it (§5.3 stem responsibility)
    std::string bundlePath;        // local install location (per-machine)
    std::map<int, double> params;  // paramIndex -> normalized value (CRDT-synced)
    std::string blobRef;           // sha256: asset ref of the opaque state (§5.2)
    int64_t blobVersion = 0;       // LWW version counter
};

/** §5.3 freeze / auto-stem state (v1 granularity: whole track). The stem is
    the track's full wet render [stemStart, stemStart+stemLength); when a
    client substitutes it, clips + chain are replaced by one stem clip and
    only the (live) mixer applies on top. */
struct FreezeModel
{
    std::string stemRef;      // sha256: asset of the rendered stem; empty = none
    int64_t stemStart = 0;    // timeline position the stem starts at
    int64_t stemLength = 0;
    double fromOrd = 0.0;     // first frozen slot's ord (UI/policy; render is whole-track v1)
    int64_t version = 0;      // bumped per re-render (LWW)
    bool manual = false;      // user froze for CPU relief: everyone substitutes
};

/** U4 routing: a track sends its post-fader output to one target and may
    additionally tap sends to return tracks. */
enum class TrackKind { Audio, Bus, Return, Instrument };

struct SendModel
{
    std::string returnId;  // target return track
    float levelDb = 0.0f;
    bool preFader = false; // pre = post-chain, pre-gain/pan tap
};

struct TrackModel
{
    std::string id;
    std::string name;
    std::string colorHex;   // "#rrggbb" — shared, propagates everywhere (U2)
    double ord = 0.0;       // fractional index (C2)
    float gainDb = 0.0f;
    float pan = 0.0f;
    bool mute = false;      // shared mixer state (U2)
    bool solo = false;
    TrackKind kind = TrackKind::Audio;   // U4
    std::string output;                  // "" = master, else a bus track id
    std::vector<SendModel> sends;        // taps to return tracks
    std::vector<ClipModel> clips;
    std::vector<PluginSlotModel> chain; // insert chain, ordered by ord
    FreezeModel freeze;
};

struct ProjectModel
{
    double sampleRate = 48000.0;
    float masterGainDb = 0.0f;
    bool loopEnabled = false;
    int64_t loopStart = 0, loopEnd = 0;
    std::vector<TrackModel> tracks;
};

inline float dbToLinear(float db) { return juce::Decibels::decibelsToGain(db); }

} // namespace daw::engine
