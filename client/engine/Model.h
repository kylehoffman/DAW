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

struct ClipModel
{
    std::string id;
    std::string assetRef;   // content hash (C3); resolved via SampleCache
    int64_t start = 0;      // timeline samples
    int64_t offset = 0;
    int64_t length = 0;
    float gainDb = 0.0f;
    int64_t fadeInSamples = 0, fadeOutSamples = 0;
};

struct PluginSlotModel
{
    std::string id;
    double ord = 0.0;              // chain position (fractional index, C2)
    std::string name;              // from ident JSON
    std::string bundlePath;        // local install location (per-machine)
    std::map<int, double> params;  // paramIndex -> normalized value (CRDT-synced)
    std::string blobRef;           // sha256: asset ref of the opaque state (§5.2)
    int64_t blobVersion = 0;       // LWW version counter
};

struct TrackModel
{
    std::string id;
    std::string name;
    double ord = 0.0;       // fractional index (C2)
    float gainDb = 0.0f;
    float pan = 0.0f;
    std::vector<ClipModel> clips;
    std::vector<PluginSlotModel> chain; // insert chain, ordered by ord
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
