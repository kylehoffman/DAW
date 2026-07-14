// RT playback engine: reads one snapshot per callback (C1), renders clips
// with gain/fades, equal-power pan, mixes to a stereo master bus.
// No locks, no allocation, no I/O on the render path.
#pragma once

#include "Snapshot.h"
#include "SnapshotExchange.h"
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
    explicit Engine(SnapshotExchange& exchange) : exchange_(exchange) {}

    Transport& transport() { return transport_; }

    /** RT callback body. Output buffer must be stereo (2 channels). */
    void render(float* const* out, int numChannels, int numSamples) noexcept
    {
        for (int ch = 0; ch < numChannels; ++ch)
            juce::FloatVectorOperations::clear(out[ch], numSamples);

        const Snapshot* snap = exchange_.acquire();
        lastRenderedVersion_.store(snap->version, std::memory_order_relaxed);

        if (!transport_.playing.load(std::memory_order_relaxed) || numChannels < 2)
            return;

        int64_t pos = transport_.position.load(std::memory_order_relaxed);
        int rendered = 0;
        while (rendered < numSamples)
        {
            int chunk = numSamples - rendered;
            if (snap->loopEnabled && pos < snap->loopEnd)
                chunk = (int) juce::jmin<int64_t>(chunk, snap->loopEnd - pos);

            renderSpan(*snap, pos, out, rendered, chunk);
            pos += chunk;
            rendered += chunk;

            if (snap->loopEnabled && pos >= snap->loopEnd)
                pos = snap->loopStart;
        }
        transport_.position.store(pos, std::memory_order_relaxed);
    }

    uint64_t lastRenderedVersion() const { return lastRenderedVersion_.load(std::memory_order_relaxed); }

private:
    void renderSpan(const Snapshot& snap, int64_t pos,
                    float* const* out, int outOffset, int numSamples) noexcept
    {
        for (const auto& track : snap.tracks)
        {
            // equal-power pan
            const float angle = (track.pan + 1.0f) * juce::MathConstants<float>::pi / 4.0f;
            const float gL = track.gain * std::cos(angle) * juce::MathConstants<float>::sqrt2;
            const float gR = track.gain * std::sin(angle) * juce::MathConstants<float>::sqrt2;

            for (const auto& clip : track.clips)
            {
                if (clip.source == nullptr) continue; // placeholder clip (asset syncing)
                const int64_t clipEnd = clip.startSample + clip.length;
                if (clip.startSample >= pos + numSamples || clipEnd <= pos)
                    continue; // clips sorted by start: could early-break; linear scan is fine at P1 scale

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

                    const float g = clip.gain * fade * snap.masterGain;
                    const int outIdx = outOffset + (int) (i - pos);
                    const float sL = src->getSample(0, (int) srcIdx);
                    const float sR = src->getNumChannels() > 1 ? src->getSample(1, (int) srcIdx) : sL;
                    out[0][outIdx] += sL * g * gL;
                    out[1][outIdx] += sR * g * gR;
                }
            }
        }
    }

    SnapshotExchange& exchange_;
    Transport transport_;
    std::atomic<uint64_t> lastRenderedVersion_ { 0 };
};

} // namespace daw::engine
