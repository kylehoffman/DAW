// §5.3 stem rendering: one track's full wet output (clips through its whole
// insert chain — v1 whole-track granularity per PLAN), rendered offline with
// DEDICATED sandbox instances so the live engine's proxies are never touched.
//
// Used by both the manual freeze action and the auto-stem service; export's
// per-track stems go through the same function (one mechanism, three
// features).
#pragma once

#include "../engine/OfflineRenderer.h"
#include "../plugins/PluginProxy.h"
#include <juce_cryptography/juce_cryptography.h>

namespace daw::render
{

struct StemResult
{
    bool ok = false;
    juce::File wavFile;       // rendered stem on disk (temp; caller uploads)
    int64_t stemStart = 0;
    int64_t stemLength = 0;
    juce::String error;
};

/** End of a track's material, plus a tail pad for reverbs/delays. */
inline int64_t trackEndSample(const daw::engine::TrackModel& t)
{
    int64_t end = 0;
    for (const auto& c : t.clips) end = std::max(end, c.start + c.length);
    return end;
}

/** Fetch blob bytes for a slot (empty block = none). Signature kept
    injectable so tests can bypass the asset store. */
using BlobFetcher = std::function<juce::MemoryBlock(const std::string& blobRef)>;

/** Render `trackId`'s stem from `model`. Launches one sandbox per chain
    slot (bundlePath from the model), applies CRDT params + state blob,
    renders [0, trackEnd + tailPad), writes a 32f WAV. Blocking; run on a
    worker thread. */
inline StemResult renderTrackStem(const daw::engine::ProjectModel& model,
                                  const std::string& trackId,
                                  daw::engine::SampleCache& cache,
                                  const juce::File& pluginHostBin,
                                  const BlobFetcher& fetchBlob = {},
                                  int64_t tailPadSamples = 48000)
{
    using namespace daw::engine;
    StemResult result;

    const TrackModel* track = nullptr;
    for (const auto& t : model.tracks)
        if (t.id == trackId) { track = &t; break; }
    if (track == nullptr) { result.error = "no such track"; return result; }

    const int64_t end = trackEndSample(*track);
    if (end <= 0) { result.error = "track has no material"; return result; }

    // solo the track: a model containing only it (master gain neutral —
    // stems are pre-mixer by definition, the C1 substitution keeps the
    // track mixer live on top)
    ProjectModel solo;
    solo.sampleRate = model.sampleRate;
    TrackModel soloTrack = *track;
    soloTrack.gainDb = 0.0f;
    soloTrack.pan = 0.0f;
    soloTrack.freeze = {}; // never render a stem from a stem
    solo.tracks.push_back(std::move(soloTrack));

    // dedicated sandboxes for this render
    std::map<std::string, std::unique_ptr<daw::plugins::PluginProxy>> proxies;
    for (const auto& slot : solo.tracks[0].chain)
    {
        if (slot.bundlePath.empty())
        {
            result.error = "slot " + juce::String(slot.id) + " has no local bundle";
            return result; // caller policy: only the owner renders stems
        }
        auto proxy = std::make_unique<daw::plugins::PluginProxy>(
            pluginHostBin, "VST3", juce::String(slot.bundlePath));
        if (!proxy->launch(model.sampleRate, 2048))
        {
            result.error = "sandbox launch failed for " + juce::String(slot.id);
            return result;
        }
        if (!slot.blobRef.empty() && fetchBlob)
        {
            const auto bytes = fetchBlob(slot.blobRef);
            if (bytes.getSize() > 0)
                proxy->setStateB64(juce::Base64::toBase64(bytes.getData(), bytes.getSize()));
        }
        for (const auto& [index, value] : slot.params)
            proxy->setParam(index, value);

        // settle (P0-E lesson): params/state reach the processor on the next
        // audio blocks; pump a few so latency + state are live before render
        std::vector<float> z(512, 0.0f);
        float* zs[2] = { z.data(), z.data() };
        for (int i = 0; i < 4; ++i) proxy->process(zs, 2, 512);
        juce::Thread::sleep(20);

        proxies[slot.id] = std::move(proxy);
    }

    OfflineRenderer renderer(cache);
    renderer.resolveProcessor = [&](const std::string& id) -> RtProcessor* {
        const auto it = proxies.find(id);
        return it != proxies.end() ? it->second.get() : nullptr;
    };
    renderer.resolveLatency = [&](const std::string& id) {
        const auto it = proxies.find(id);
        return it != proxies.end() ? it->second->latencySamples() : 0;
    };

    result.stemStart = 0;
    result.stemLength = end + tailPadSamples;
    result.wavFile = juce::File::getSpecialLocation(juce::File::tempDirectory)
                         .getChildFile("daw-stems")
                         .getChildFile("stem-" + juce::Uuid().toDashedString().substring(0, 8) + ".wav");
    result.wavFile.getParentDirectory().createDirectory();

    const auto r = renderer.renderToWav(solo, result.stemStart, result.stemLength,
                                        result.wavFile, /*bitDepth 32f*/ 0);
    for (auto& [id, p] : proxies) p->shutdown();

    result.ok = r.ok;
    result.error = r.error;
    return result;
}

} // namespace daw::render
