// Snapshot compiler: ProjectModel -> immutable C1 Snapshot, published via
// SnapshotExchange. Runs on the message thread; all allocation happens here.
#pragma once

#include "Model.h"
#include "SampleCache.h"
#include "SnapshotExchange.h"
#include <algorithm>

namespace daw::engine
{

class Compiler
{
public:
    Compiler(SampleCache& cache, SnapshotExchange& exchange)
        : cache_(cache), exchange_(exchange) {}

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
            snap->tracks.push_back(std::move(node));
        }

        const uint64_t v = snap->version;
        exchange_.publish(snap.release());
        return v;
    }

private:
    SampleCache& cache_;
    SnapshotExchange& exchange_;
    uint64_t version_ = 0;
};

} // namespace daw::engine
