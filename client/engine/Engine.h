// RT playback engine: reads one snapshot per callback (C1), renders clips
// with gain/fades, equal-power pan, mixes to a stereo master bus.
// No locks, no allocation, no I/O on the render path.
#pragma once

#include "Snapshot.h"
#include "SnapshotExchange.h"
#include <array>
#include <atomic>

namespace daw::engine
{

// Local transport (play/stop/position are per-user, not synced project state).
struct Transport
{
    std::atomic<bool> playing { false };
    std::atomic<int64_t> position { 0 }; // engine-rate samples; RT advances while playing

    void seek(int64_t sample) { position.store(sample, std::memory_order_relaxed); }
};

class Engine
{
public:
    static constexpr int kMaxBlock = 4096;
    static constexpr int kMaxPdcTracks = 64;   // PLAN §2.4 trackSoftCap
    static constexpr int kMaxDelay = 16384;    // max compensable chain latency

    explicit Engine(SnapshotExchange& exchange) : exchange_(exchange)
    {
        // all render-path storage preallocated here (message thread)
        for (auto& s : scratch_) s.assign(kMaxBlock, 0.0f);
        for (auto& pair : accum_) // U4 bus/return summing buffers (~512 KB)
            for (auto& ch : pair) ch.assign(kMaxBlock, 0.0f);
        delays_.resize(kMaxPdcTracks);
        for (auto& d : delays_)
        {
            d.l.assign(kMaxDelay, 0.0f);
            d.r.assign(kMaxDelay, 0.0f);
        }
    }

    Transport& transport() { return transport_; }

    /** §4.4 LIVE monitor input. RT thread, once per callback BEFORE
        render(); the pointers are only valid for that callback. Monitored
        tracks mix this into their scratch ahead of the chain. */
    void setLiveInput(const float* const* inputs, int numInputs) noexcept
    {
        liveIn_ = inputs;
        liveInChannels_ = inputs != nullptr ? numInputs : 0;
    }

    /** RT callback body. Output buffer must be stereo (2 channels). */
    void render(float* const* out, int numChannels, int numSamples) noexcept
    {
        for (int ch = 0; ch < numChannels; ++ch)
            juce::FloatVectorOperations::clear(out[ch], numSamples);

        const Snapshot* snap = exchange_.acquire();
        lastRenderedVersion_.store(snap->version, std::memory_order_relaxed);

        if (numChannels < 2)
            return;

        if (!transport_.playing.load(std::memory_order_relaxed))
        {
            // stopped: monitored tracks still run live input -> chain
            renderSpan(*snap, transport_.position.load(std::memory_order_relaxed),
                       out, 0, juce::jmin(numSamples, kMaxBlock), /*monitorOnly=*/true);
            return;
        }

        int64_t pos = transport_.position.load(std::memory_order_relaxed);
        int rendered = 0;
        while (rendered < numSamples)
        {
            // U5: a jump in the timeline (seek, loop wrap, restart) means
            // instruments must release everything from the previous position
            discontinuity_ = pos != expectedPos_;
            int chunk = juce::jmin(numSamples - rendered, kMaxBlock); // scratch bound
            if (snap->loopEnabled && pos < snap->loopEnd)
                chunk = (int) juce::jmin<int64_t>(chunk, snap->loopEnd - pos);

            renderSpan(*snap, pos, out, rendered, chunk, /*monitorOnly=*/false);
            pos += chunk;
            expectedPos_ = pos;
            rendered += chunk;

            if (snap->loopEnabled && pos >= snap->loopEnd)
                pos = snap->loopStart;
        }
        transport_.position.store(pos, std::memory_order_relaxed);
    }

    uint64_t lastRenderedVersion() const { return lastRenderedVersion_.load(std::memory_order_relaxed); }

    // ---- U3 metering: RT writes peak-holds, the UI consumes + decays --------
    static constexpr int kMaxMeterTracks = 64;

    /** Post-fader peak since the last consume (UI thread; resets the hold). */
    float consumeTrackPeak(int trackIndex) noexcept
    {
        if (trackIndex < 0 || trackIndex >= kMaxMeterTracks) return 0.0f;
        return trackPeaks_[(size_t) trackIndex].exchange(0.0f, std::memory_order_relaxed);
    }
    float consumeMasterPeak() noexcept
    {
        return masterPeak_.exchange(0.0f, std::memory_order_relaxed);
    }

private:
    void renderSpan(const Snapshot& snap, int64_t pos,
                    float* const* out, int outOffset, int numSamples,
                    bool monitorOnly) noexcept
    {
        // U4: clear accumulation buffers for bus/return tracks up front —
        // earlier tracks in the (topological) walk deposit into them
        int trackIndex = 0;
        for (const auto& track : snap.tracks)
        {
            const int ti = trackIndex++;
            const bool summingNode = track.kind == 1 || track.kind == 2; // bus/return
            if (summingNode && ti < kMaxMeterTracks)
            {
                juce::FloatVectorOperations::clear(accum_[(size_t) ti][0].data(), numSamples);
                juce::FloatVectorOperations::clear(accum_[(size_t) ti][1].data(), numSamples);
            }
        }

        trackIndex = 0;
        for (const auto& track : snap.tracks)
        {
            const int ti = trackIndex++;
            if (monitorOnly && !track.monitor)
                continue; // transport stopped: only monitored tracks run

            // 1. track input: audio/instrument = clip mix; bus/return = what
            //    upstream tracks deposited into this node's accumulator
            float* s[2] = { scratch_[0].data(), scratch_[1].data() };
            const bool summing = track.kind == 1 || track.kind == 2;
            if (summing && ti < kMaxMeterTracks)
            {
                juce::FloatVectorOperations::copy(s[0], accum_[(size_t) ti][0].data(), numSamples);
                juce::FloatVectorOperations::copy(s[1], accum_[(size_t) ti][1].data(), numSamples);
            }
            else
            {
                juce::FloatVectorOperations::clear(s[0], numSamples);
                juce::FloatVectorOperations::clear(s[1], numSamples);
                if (!monitorOnly)
                    mixClips(track, pos, s, numSamples);
            }

            // 1b. §4.4 LIVE monitor: add the live input so the chain hears
            //     clips + input in ONE pass (how you hear your Archetype tone).
            //     All input channels sum to both sides: a mono source (guitar
            //     on input 2) lands centered; per-track input pick is v1.x.
            if (track.monitor && liveInChannels_ > 0)
                for (int ic = 0; ic < liveInChannels_; ++ic)
                    if (liveIn_[ic] != nullptr)
                    {
                        juce::FloatVectorOperations::add(s[0], liveIn_[ic] + outOffset, numSamples);
                        juce::FloatVectorOperations::add(s[1], liveIn_[ic] + outOffset, numSamples);
                    }

            // 2. insert chain (sandboxed plugins; dead ones bypass inside).
            //    U5 instrument tracks: chain[0] is the instrument — it gets
            //    this block's note events; the rest are ordinary effects.
            size_t chainStart = 0;
            if (track.kind == 3 && !track.chain.empty())
            {
                int numEvents = 0;
                if (discontinuity_) // seek/loop/restart: silence stuck notes
                    midiEvents_[numEvents++] = { 0, 0xB0, 123, 0 };
                if (!monitorOnly)
                    for (const auto& clip : track.clips)
                        for (const auto& n : clip.notes)
                        {
                            if (numEvents >= kMaxMidiEvents - 1) break;
                            if (n.startSample >= pos && n.startSample < pos + numSamples)
                                midiEvents_[numEvents++] = { (int) (n.startSample - pos),
                                                             0x90, n.pitch, n.velocity };
                            if (n.endSample >= pos && n.endSample < pos + numSamples
                                && numEvents < kMaxMidiEvents)
                                midiEvents_[numEvents++] = { (int) (n.endSample - pos),
                                                             0x80, n.pitch, 0 };
                        }
                std::sort(midiEvents_, midiEvents_ + numEvents,
                          [](const RtMidiEvent& a, const RtMidiEvent& b) {
                              return a.sampleOffset < b.sampleOffset;
                          });
                if (track.chain[0] != nullptr)
                    track.chain[0]->processMidi(s, 2, numSamples, midiEvents_, numEvents);
                chainStart = 1;
            }
            for (size_t ci = chainStart; ci < track.chain.size(); ++ci)
                if (track.chain[ci] != nullptr) track.chain[ci]->process(s, 2, numSamples);

            // 3. PDC: delay this track to align with the longest chain.
            //    Monitored tracks skip it — monitoring wants minimum latency,
            //    alignment only matters for playback (§4.4).
            if (!track.monitor && track.delayComp > 0 && ti < kMaxPdcTracks)
                applyDelay(delays_[(size_t) ti],
                           (int) juce::jmin<int64_t>(track.delayComp, kMaxDelay - 1),
                           s, numSamples);

            // 3b. pre-fader send taps (post-chain, post-PDC; pre gain/pan)
            for (const auto& send : track.sends)
                if (send.preFader && send.returnIndex < kMaxMeterTracks)
                {
                    juce::FloatVectorOperations::addWithMultiply(
                        accum_[(size_t) send.returnIndex][0].data(), s[0], send.level, numSamples);
                    juce::FloatVectorOperations::addWithMultiply(
                        accum_[(size_t) send.returnIndex][1].data(), s[1], send.level, numSamples);
                }

            // 4. equal-power pan + track gain (fader). Master gain is NOT
            //    part of the fader — it applies once, at the master sum.
            const bool toMaster = track.outputIndex < 0;
            const float angle = (track.pan + 1.0f) * juce::MathConstants<float>::pi / 4.0f;
            const float gL = track.gain * std::cos(angle) * juce::MathConstants<float>::sqrt2;
            const float gR = track.gain * std::sin(angle) * juce::MathConstants<float>::sqrt2;

            // 4b. post-fader sends tap the faded signal (console-style:
            //     independent of the master fader)
            for (const auto& send : track.sends)
                if (!send.preFader && send.returnIndex < kMaxMeterTracks)
                {
                    juce::FloatVectorOperations::addWithMultiply(
                        accum_[(size_t) send.returnIndex][0].data(), s[0],
                        send.level * gL, numSamples);
                    juce::FloatVectorOperations::addWithMultiply(
                        accum_[(size_t) send.returnIndex][1].data(), s[1],
                        send.level * gR, numSamples);
                }

            // 5. route: master out (with master gain), or into the target bus
            if (toMaster)
            {
                juce::FloatVectorOperations::addWithMultiply(
                    out[0] + outOffset, s[0], gL * snap.masterGain, numSamples);
                juce::FloatVectorOperations::addWithMultiply(
                    out[1] + outOffset, s[1], gR * snap.masterGain, numSamples);
            }
            else if (track.outputIndex < kMaxMeterTracks)
            {
                juce::FloatVectorOperations::addWithMultiply(
                    accum_[(size_t) track.outputIndex][0].data(), s[0], gL, numSamples);
                juce::FloatVectorOperations::addWithMultiply(
                    accum_[(size_t) track.outputIndex][1].data(), s[1], gR, numSamples);
            }

            // U3 metering: post-fader peak-hold (single RT writer; UI consumes)
            if (ti < kMaxMeterTracks)
            {
                const auto rangeL = juce::FloatVectorOperations::findMinAndMax(s[0], numSamples);
                const auto rangeR = juce::FloatVectorOperations::findMinAndMax(s[1], numSamples);
                const float peak = juce::jmax(std::abs(rangeL.getStart()), rangeL.getEnd(),
                                              std::abs(rangeR.getStart()), rangeR.getEnd())
                                   * juce::jmax(gL, gR);
                auto& slot = trackPeaks_[(size_t) ti];
                if (peak > slot.load(std::memory_order_relaxed))
                    slot.store(peak, std::memory_order_relaxed);
            }
        }

        // master bus peak over the freshly summed span
        const auto mL = juce::FloatVectorOperations::findMinAndMax(out[0] + outOffset, numSamples);
        const auto mR = juce::FloatVectorOperations::findMinAndMax(out[1] + outOffset, numSamples);
        const float mp = juce::jmax(std::abs(mL.getStart()), mL.getEnd(),
                                    std::abs(mR.getStart()), mR.getEnd());
        if (mp > masterPeak_.load(std::memory_order_relaxed))
            masterPeak_.store(mp, std::memory_order_relaxed);
    }

    void mixClips(const TrackNode& track, int64_t pos, float* const* s, int numSamples) noexcept
    {
        for (const auto& clip : track.clips)
        {
            if (clip.source == nullptr) continue; // placeholder clip (asset syncing)
            const int64_t clipEnd = clip.startSample + clip.length;
            if (clip.startSample >= pos + numSamples || clipEnd <= pos)
                continue;

            const int64_t spanStart = juce::jmax(pos, clip.startSample);
            const int64_t spanEnd   = juce::jmin(pos + numSamples, clipEnd);
            const auto* src = clip.source.get();
            const int64_t srcAvail = src->getNumSamples();

            for (int64_t i = spanStart; i < spanEnd; ++i)
            {
                const int64_t inClip = i - clip.startSample;
                const int64_t srcIdx = clip.offset + inClip;
                if (srcIdx < 0 || srcIdx >= srcAvail) continue;

                float fade = 1.0f;
                if (clip.fadeIn.lengthSamples > 0 && inClip < clip.fadeIn.lengthSamples)
                    fade *= (float) inClip / (float) clip.fadeIn.lengthSamples;
                const int64_t fromEnd = clip.length - inClip;
                if (clip.fadeOut.lengthSamples > 0 && fromEnd <= clip.fadeOut.lengthSamples)
                    fade *= (float) fromEnd / (float) clip.fadeOut.lengthSamples;

                const float g = clip.gain * fade;
                const int idx = (int) (i - pos);
                const float sL = src->getSample(0, (int) srcIdx);
                const float sR = src->getNumChannels() > 1 ? src->getSample(1, (int) srcIdx) : sL;
                s[0][idx] += sL * g;
                s[1][idx] += sR * g;
            }
        }
    }

    struct DelayLine
    {
        std::vector<float> l, r;
        int w = 0;
    };

    static void applyDelay(DelayLine& d, int delaySamples, float* const* s, int n) noexcept
    {
        const int len = (int) d.l.size();
        int w = d.w;
        for (int i = 0; i < n; ++i)
        {
            const int r = (w - delaySamples + len) % len;
            d.l[w] = s[0][i]; s[0][i] = d.l[r];
            d.r[w] = s[1][i]; s[1][i] = d.r[r];
            w = (w + 1) % len;
        }
        d.w = w;
    }

    SnapshotExchange& exchange_;
    Transport transport_;
    std::atomic<uint64_t> lastRenderedVersion_ { 0 };
    std::atomic<float> trackPeaks_[kMaxMeterTracks] {};
    std::atomic<float> masterPeak_ { 0.0f };
    std::vector<float> scratch_[2];
    std::array<std::array<std::vector<float>, 2>, kMaxMeterTracks> accum_; // U4

    // U5 MIDI (RT-only state; preallocated event buffer)
    static constexpr int kMaxMidiEvents = 512;
    RtMidiEvent midiEvents_[kMaxMidiEvents];
    int64_t expectedPos_ = -1; // next contiguous position; mismatch = jump
    bool discontinuity_ = false;
    std::vector<DelayLine> delays_;
    const float* const* liveIn_ = nullptr; // valid within one callback only
    int liveInChannels_ = 0;
};

} // namespace daw::engine
