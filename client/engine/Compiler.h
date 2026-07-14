// Snapshot compiler: ProjectModel -> immutable C1 Snapshot, published via
// SnapshotExchange. Runs on the message thread; all allocation happens here.
#pragma once

#include "Model.h"
#include "SampleCache.h"
#include "SnapshotExchange.h"
#include <algorithm>
#include <functional>

namespace daw::engine
{

class Compiler
{
public:
    Compiler(SampleCache& cache, SnapshotExchange& exchange)
        : cache_(cache), exchange_(exchange) {}

    /** Plugin integration (P4): the owner (AppState) maps slot ids to live
        sandbox proxies and their reported latencies. Unset / nullptr =
        the slot renders as a bypass (not installed, launching, or dead). */
    std::function<RtProcessor*(const std::string& slotId)> resolveProcessor;
    std::function<int(const std::string& slotId)> resolveLatency;

    /** Compile and publish. Returns the published version. */
    uint64_t compileAndPublish(const ProjectModel& model)
    {
        auto snap = std::make_unique<Snapshot>();
        snap->version = ++version_;
        snap->sampleRate = model.sampleRate;
        snap->masterGain = dbToLinear(model.masterGainDb);
        snap->loopEnabled = model.loopEnabled;
        snap->loopStart = model.loopStart;
        snap->loopEnd = model.loopEnd;

        // tracks ordered by fractional index, id tiebreak (C2)
        std::vector<const TrackModel*> ordered;
        ordered.reserve(model.tracks.size());
        for (const auto& t : model.tracks) ordered.push_back(&t);
        std::sort(ordered.begin(), ordered.end(), [](const TrackModel* a, const TrackModel* b) {
            return a->ord != b->ord ? a->ord < b->ord : a->id < b->id;
        });

        snap->tracks.reserve(ordered.size());
        for (const TrackModel* tm : ordered)
        {
            TrackNode node;
            node.gain = dbToLinear(tm->gainDb);
            node.pan = juce::jlimit(-1.0f, 1.0f, tm->pan);
            node.clips.reserve(tm->clips.size());

            std::vector<const ClipModel*> clips;
            clips.reserve(tm->clips.size());
            for (const auto& c : tm->clips) clips.push_back(&c);
            std::sort(clips.begin(), clips.end(), [](const ClipModel* a, const ClipModel* b) {
                return a->start != b->start ? a->start < b->start : a->id < b->id;
            });

            for (const ClipModel* cm : clips)
            {
                ClipInstance ci;
                ci.source = cache_.get(cm->assetRef); // null = placeholder (still syncing)
                ci.startSample = cm->start;
                ci.offset = cm->offset;
                ci.length = cm->length;
                ci.gain = dbToLinear(cm->gainDb);
                ci.fadeIn.lengthSamples = cm->fadeInSamples;
                ci.fadeOut.lengthSamples = cm->fadeOutSamples;
                node.clips.push_back(std::move(ci));
            }

            // insert chain, chain-ordered (ord + id tiebreak); latency summed for PDC
            std::vector<const PluginSlotModel*> slots;
            slots.reserve(tm->chain.size());
            for (const auto& s : tm->chain) slots.push_back(&s);
            std::sort(slots.begin(), slots.end(), [](auto* a, auto* b) {
                return a->ord != b->ord ? a->ord < b->ord : a->id < b->id;
            });
            int64_t chainLatency = 0;
            for (const auto* sm : slots)
            {
                node.chain.push_back(resolveProcessor ? resolveProcessor(sm->id) : nullptr);
                chainLatency += resolveLatency ? resolveLatency(sm->id) : 0;
            }
            node.delayComp = chainLatency; // temporarily the track's own latency
            snap->tracks.push_back(std::move(node));
        }

        // PDC (linear routing): delay every track by (maxLatency - ownLatency)
        int64_t maxLatency = 0;
        for (const auto& t : snap->tracks) maxLatency = std::max(maxLatency, t.delayComp);
        for (auto& t : snap->tracks) t.delayComp = maxLatency - t.delayComp;
        lastMaxChainLatency_ = maxLatency; // offline render trims this shift

        const uint64_t v = snap->version;
        exchange_.publish(snap.release());
        return v;
    }

    /** Max summed chain latency of the last compile — with linear-routing
        PDC every track is uniformly this late relative to the timeline. */
    int64_t lastMaxChainLatency() const { return lastMaxChainLatency_; }

private:
    SampleCache& cache_;
    SnapshotExchange& exchange_;
    uint64_t version_ = 0;
    int64_t lastMaxChainLatency_ = 0;
};

} // namespace daw::engine
