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

    /** §4.4 LIVE monitor (local-only, never in the CRDT): return true for
        the track whose chain should hear the live input. */
    std::function<bool(const TrackModel&)> isMonitored;

    /** §5.3 stem substitution policy. Return true to replace the track's
        clips + chain with its rendered stem (freeze / missing plugin).
        Default: manual freeze, or a stem exists and some chain slot doesn't
        resolve to a live processor on THIS machine (not installed / dead). */
    std::function<bool(const TrackModel&)> shouldSubstituteStem =
        [this](const TrackModel& t) {
            if (t.freeze.stemRef.empty()) return false;
            if (t.freeze.manual) return true;
            for (const auto& s : t.chain)
                if (resolveProcessor == nullptr || resolveProcessor(s.id) == nullptr)
                    return true;
            return false;
        };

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

        // U2 mute/solo: any solo implies every non-soloed track is muted.
        // Mute silences the OUTPUT (gain 0) — chains keep running so plugin
        // state stays warm and the monitor path still works, like a console.
        bool anySolo = false;
        for (const auto& t : model.tracks) anySolo = anySolo || t.solo;

        snap->tracks.reserve(ordered.size());
        for (const TrackModel* tm : ordered)
        {
            const bool silenced = tm->mute || (anySolo && !tm->solo);
            TrackNode node;
            node.gain = silenced ? 0.0f : dbToLinear(tm->gainDb);
            node.pan = juce::jlimit(-1.0f, 1.0f, tm->pan);
            node.monitor = isMonitored && isMonitored(*tm);

            // §5.3: substitute the rendered stem for clips + chain when the
            // policy says so and the stem audio is actually available; the
            // mixer stays live on top. Frozen tracks add no chain latency.
            if (shouldSubstituteStem && shouldSubstituteStem(*tm))
            {
                if (auto stem = cache_.get(tm->freeze.stemRef))
                {
                    ClipInstance ci;
                    ci.source = std::move(stem);
                    ci.startSample = tm->freeze.stemStart;
                    ci.offset = 0;
                    ci.length = tm->freeze.stemLength;
                    ci.gain = 1.0f;
                    node.clips.push_back(std::move(ci));
                    node.delayComp = 0;
                    snap->tracks.push_back(std::move(node));
                    continue;
                }
                // stem not downloaded yet: fall through to the live path
                // (unresolvable slots bypass; peers hear dry until it lands)
            }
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
