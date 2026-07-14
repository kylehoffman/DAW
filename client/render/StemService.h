// §5.3 auto-stem service: "owner tweaks a knob → peer's stem updates
// without either user doing anything."
//
// Watches the project model for changes to the stem-relevant content of
// tracks THIS user is responsible for (any chain slot with
// ownerUserId == me, or a manual freeze this client requested), debounces,
// then re-renders the stem with dedicated sandboxes (StemRender), uploads
// it to the asset store, and writes freeze {stemRef, version+1} into the
// CRDT — peers' resolveAssets download it and their compiler substitutes.
//
// Drive by calling poll(model) from the message-thread timer after each
// recompile; renders run on a private worker thread.
#pragma once

#include "StemRender.h"
#include "../crdt/ProjectDoc.h"
#include "../net/TransferManager.h"
#include <atomic>
#include <thread>

namespace daw::render
{

class StemService
{
public:
    StemService(crdt::ProjectDoc& doc, daw::engine::SampleCache& cache,
                net::TransferManager& transfers, juce::File pluginHostBin,
                int debounceMs = 1500)
        : doc_(doc), cache_(cache), transfers_(transfers),
          hostBin_(std::move(pluginHostBin)), debounceMs_(debounceMs) {}

    ~StemService()
    {
        for (auto& [id, w] : watched_)
            if (w.worker.joinable()) w.worker.join();
    }

    std::function<void()> onStemPublished; // UI/refresh hook (worker thread!)

    /** Mark a track manually frozen (CPU relief). Next poll renders it. */
    void requestFreeze(const std::string& trackId) { manualFreeze_.insert(trackId); }
    void requestUnfreeze(const std::string& trackId)
    {
        manualFreeze_.erase(trackId);
        doc_.clearTrackFreeze(trackId);
    }

    /** Call after each model rebuild (message thread). */
    void poll(const daw::engine::ProjectModel& model)
    {
        const auto now = juce::Time::getMillisecondCounter();
        for (const auto& t : model.tracks)
        {
            if (!responsibleFor(t)) continue;
            auto& w = watched_[t.id];
            const juce::String hash = contentHash(t);
            if (hash != w.lastSeenHash)
            {
                w.lastSeenHash = hash;
                w.dirtySince = now; // (re)start the debounce window
            }
            const bool dirty = w.lastRenderedHash != w.lastSeenHash;
            const bool settled = w.dirtySince != 0 && now - w.dirtySince >= (uint32_t) debounceMs_;
            if (dirty && settled && !w.rendering.load())
                startRender(t, w, model.sampleRate);
        }
    }

    /** Stem-relevant content: clips + chain (params, blobs, order). The
        track mixer is NOT included — it stays live on top of the stem. */
    static juce::String contentHash(const daw::engine::TrackModel& t)
    {
        juce::String s;
        for (const auto& c : t.clips)
            s << c.id << '|' << c.assetRef << '|' << c.start << '|' << c.offset << '|'
              << c.length << '|' << c.gainDb << '|' << c.fadeInSamples << '|'
              << c.fadeOutSamples << ';';
        for (const auto& p : t.chain)
        {
            s << p.id << '|' << p.ord << '|' << p.blobRef << '|' << p.blobVersion << '|';
            for (const auto& [i, v] : p.params) s << i << '=' << v << ',';
            s << ';';
        }
        return juce::SHA256(s.toRawUTF8(), s.getNumBytesAsUTF8()).toHexString();
    }

private:
    struct Watched
    {
        juce::String lastSeenHash, lastRenderedHash;
        uint32_t dirtySince = 0;
        std::atomic<bool> rendering { false };
        std::thread worker;
        int64_t version = 0;
    };

    bool responsibleFor(const daw::engine::TrackModel& t) const
    {
        if (manualFreeze_.count(t.id)) return true;
        for (const auto& s : t.chain)
            if (s.ownerUserId == doc_.userId() && !s.bundlePath.empty())
                return true;
        return false;
    }

    void startRender(const daw::engine::TrackModel& track, Watched& w, double sampleRate)
    {
        w.rendering.store(true);
        if (w.worker.joinable()) w.worker.join();
        const juce::String hashAtStart = w.lastSeenHash;
        const bool manual = manualFreeze_.count(track.id) > 0;
        const double fromOrd = track.chain.empty() ? 0.0 : track.chain.front().ord;

        // copy the inputs; render + upload on a worker
        w.worker = std::thread([this, &w, track, hashAtStart, manual, fromOrd, sampleRate] {
            daw::engine::ProjectModel solo;
            solo.sampleRate = sampleRate;
            solo.tracks.push_back(track);

            const auto stem = renderTrackStem(
                solo, track.id, cache_, hostBin_,
                [this](const std::string& ref) -> juce::MemoryBlock {
                    const juce::File f = transfers_.download(juce::String(ref));
                    juce::MemoryBlock mb;
                    if (f.existsAsFile()) f.loadFileAsData(mb);
                    return mb;
                });
            if (!stem.ok) { w.rendering.store(false); return; }

            const auto up = transfers_.upload(stem.wavFile);
            if (up.ok)
            {
                // land it in the local cache under its ref, then publish
                cache_.load(up.assetRef.toStdString(), stem.wavFile);
                doc_.setTrackFreeze(track.id, up.assetRef.toStdString(),
                                    stem.stemStart, stem.stemLength, fromOrd,
                                    ++w.version, manual);
                w.lastRenderedHash = hashAtStart;
                if (onStemPublished) onStemPublished();
            }
            stem.wavFile.deleteFile();
            w.rendering.store(false);
        });
    }

    crdt::ProjectDoc& doc_;
    daw::engine::SampleCache& cache_;
    net::TransferManager& transfers_;
    juce::File hostBin_;
    int debounceMs_;
    std::map<std::string, Watched> watched_;
    std::set<std::string> manualFreeze_;
};

} // namespace daw::render
