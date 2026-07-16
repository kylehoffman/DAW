// Snapshot compiler: ProjectModel -> immutable C1 Snapshot, published via
// SnapshotExchange. Runs on the message thread; all allocation happens here.
#pragma once

#include "Model.h"
#include "SampleCache.h"
#include "SnapshotExchange.h"
#include <algorithm>
#include <functional>
#include <map>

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

        // U4: TOPOLOGICAL track order — audio, then buses, then returns
        // (ord + id tiebreak within a kind). Senders therefore always render
        // before their receivers; the engine walks the snapshot linearly.
        std::vector<const TrackModel*> ordered;
        ordered.reserve(model.tracks.size());
        for (const auto& t : model.tracks) ordered.push_back(&t);
        // topo class: sources (audio + instrument) -> buses -> returns
        const auto topoClass = [](TrackKind k) {
            return k == TrackKind::Bus ? 1 : k == TrackKind::Return ? 2 : 0;
        };
        std::sort(ordered.begin(), ordered.end(), [&](const TrackModel* a, const TrackModel* b) {
            if (topoClass(a->kind) != topoClass(b->kind))
                return topoClass(a->kind) < topoClass(b->kind);
            return a->ord != b->ord ? a->ord < b->ord : a->id < b->id;
        });

        // id -> snapshot index (for output/send resolution)
        std::map<std::string, int> indexOf;
        for (int i = 0; i < (int) ordered.size(); ++i) indexOf[ordered[(size_t) i]->id] = i;

        // U2 mute/solo: any solo implies every non-soloed track is muted.
        // Mute silences the OUTPUT (gain 0) — chains keep running so plugin
        // state stays warm and the monitor path still works, like a console.
        bool anySolo = false;
        for (const auto& t : model.tracks) anySolo = anySolo || t.solo;

        snap->tracks.reserve(ordered.size());
        int compileIndex = 0;
        for (const TrackModel* tm : ordered)
        {
            const int myIndex = compileIndex++;
            const bool silenced = tm->mute || (anySolo && !tm->solo);
            TrackNode node;
            node.gain = silenced ? 0.0f : dbToLinear(tm->gainDb);
            node.pan = juce::jlimit(-1.0f, 1.0f, tm->pan);
            node.monitor = isMonitored && isMonitored(*tm);
            node.kind = tm->kind == TrackKind::Bus ? 1
                      : tm->kind == TrackKind::Return ? 2
                      : tm->kind == TrackKind::Instrument ? 3 : 0;

            // output routing: must point at a LATER bus (topological), else
            // master — self-loops, unknown ids, and non-bus targets fall back
            node.outputIndex = -1;
            if (!tm->output.empty())
                if (const auto it = indexOf.find(tm->output); it != indexOf.end())
                    if (it->second > myIndex
                        && ordered[(size_t) it->second]->kind == TrackKind::Bus)
                        node.outputIndex = it->second;

            // sends: only valid return targets (later by construction)
            for (const auto& send : tm->sends)
                if (const auto it = indexOf.find(send.returnId); it != indexOf.end())
                    if (ordered[(size_t) it->second]->kind == TrackKind::Return
                        && it->second > myIndex)
                        node.sends.push_back({ it->second, dbToLinear(send.levelDb),
                                               send.preFader });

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
                ci.source = cm->isMidi ? nullptr
                                       : cache_.get(cm->assetRef); // null = placeholder
                ci.startSample = cm->start;
                ci.offset = cm->offset;
                ci.length = cm->length;
                ci.gain = dbToLinear(cm->gainDb);
                ci.fadeIn.lengthSamples = cm->fadeInSamples;
                ci.fadeOut.lengthSamples = cm->fadeOutSamples;
                // U5: compile notes to timeline-absolute, windowed to the clip
                for (const auto& nm : cm->notes)
                {
                    if (nm.start < 0 || nm.start >= cm->length || nm.length <= 0) continue;
                    NoteEvent ev;
                    ev.startSample = cm->start + nm.start;
                    ev.endSample = cm->start + std::min(nm.start + nm.length, cm->length);
                    ev.pitch = (uint8_t) juce::jlimit(0, 127, nm.pitch);
                    ev.velocity = (uint8_t) juce::jlimit(1, 127, nm.velocity);
                    ci.notes.push_back(ev);
                }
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

        // U4 PDC (graph routing), computed bottom-up over the topological
        // order. At this point each node's delayComp holds its OWN chain
        // latency. For every summing point (each bus, each return, and the
        // master), all inputs must arrive equally late:
        //   totalLat(t)  = inputLat(t) + chainLat(t)
        //   inputLat(n)  = max over sources s of totalLat(s)
        //   delayComp(s) = inputLat(target(s)) - totalLat(s)
        // Send taps are post-delay, so senders into a return are aligned
        // whenever their main outputs share a summing depth (exact for the
        // flat and one-bus-deep sessions v1 targets; deeper mixed-depth
        // sends can misalign by the depth difference — documented in C2).
        {
            const int n = (int) snap->tracks.size();
            std::vector<int64_t> chainLat(n), totalLat(n, 0), inputLat(n, 0);
            for (int i = 0; i < n; ++i) chainLat[(size_t) i] = snap->tracks[(size_t) i].delayComp;

            // one topological pass: inputs only point forward, so each
            // node's inputLat is final by the time we reach it
            for (int i = 0; i < n; ++i)
            {
                const auto& t = snap->tracks[(size_t) i];
                totalLat[(size_t) i] = inputLat[(size_t) i] + chainLat[(size_t) i];
                const int target = t.outputIndex; // -1 = master handled below
                if (target >= 0)
                    inputLat[(size_t) target] = std::max(inputLat[(size_t) target],
                                                         totalLat[(size_t) i]);
                for (const auto& s : t.sends)
                    inputLat[(size_t) s.returnIndex] = std::max(
                        inputLat[(size_t) s.returnIndex], totalLat[(size_t) i]);
            }
            // master input latency = max over everything routed to master
            int64_t masterIn = 0;
            for (int i = 0; i < n; ++i)
                if (snap->tracks[(size_t) i].outputIndex < 0)
                    masterIn = std::max(masterIn, totalLat[(size_t) i]);
            // each source delays to its summing point's input latency
            for (int i = 0; i < n; ++i)
            {
                const int target = snap->tracks[(size_t) i].outputIndex;
                const int64_t targetIn = target >= 0 ? inputLat[(size_t) target] : masterIn;
                snap->tracks[(size_t) i].delayComp = targetIn - totalLat[(size_t) i];
            }
            lastMaxChainLatency_ = masterIn; // offline render trims this shift
        }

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
