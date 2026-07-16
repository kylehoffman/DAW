// Message-thread sample cache: assetRef (content hash / file path at P1) ->
// shared immutable AudioBuffer. Snapshots take shared_ptr copies at compile
// time (C1 invariant 4: handles stay valid for snapshot lifetime).
//
// P1: memory-resident WAV loads on the message thread / worker. The
// interface is deliberately handle-shaped so disk streaming can replace the
// backing store later without touching the compiler or engine.
#pragma once

#include "Snapshot.h"
#include <juce_audio_formats/juce_audio_formats.h>
#include <map>
#include <string>

namespace daw::engine
{

/** Downsampled min/max pairs for waveform drawing (U1). Computed once at
    load time on the message thread; immutable and shared like the audio. */
struct WaveformPeaks
{
    static constexpr int kSamplesPerBucket = 512;
    std::vector<std::pair<float, float>> buckets; // {min, max} across channels

    static WaveformPeaks compute(const juce::AudioBuffer<float>& buf)
    {
        WaveformPeaks p;
        const int n = buf.getNumSamples();
        p.buckets.resize((size_t) ((n + kSamplesPerBucket - 1) / kSamplesPerBucket),
                         { 0.0f, 0.0f });
        for (size_t b = 0; b < p.buckets.size(); ++b)
        {
            const int start = (int) b * kSamplesPerBucket;
            const int len = std::min(kSamplesPerBucket, n - start);
            float lo = 1.0e9f, hi = -1.0e9f;
            for (int ch = 0; ch < buf.getNumChannels(); ++ch)
            {
                const auto range = buf.findMinMax(ch, start, len);
                lo = std::min(lo, range.getStart());
                hi = std::max(hi, range.getEnd());
            }
            p.buckets[b] = { lo, hi };
        }
        return p;
    }
};

using PeaksPtr = std::shared_ptr<const WaveformPeaks>;

class SampleCache
{
public:
    SampleCache()
    {
        formats_.registerBasicFormats(); // wav/aiff/flac
    }

    /** Load (or return cached) audio for an asset. Message/worker thread only. */
    AudioSource load(const std::string& assetRef, const juce::File& file)
    {
        if (auto it = cache_.find(assetRef); it != cache_.end())
            return it->second;

        // stream overload sniffs content, not extension — cached assets are
        // stored under their content hash with no file extension
        auto stream = std::make_unique<juce::FileInputStream>(file);
        if (!stream->openedOk())
            return nullptr;
        std::unique_ptr<juce::AudioFormatReader> reader(
            formats_.createReaderFor(std::move(stream)));
        if (reader == nullptr)
            return nullptr;

        auto buf = std::make_shared<juce::AudioBuffer<float>>(
            (int) reader->numChannels, (int) reader->lengthInSamples);
        reader->read(buf.get(), 0, (int) reader->lengthInSamples, 0, true, true);
        AudioSource src = std::move(buf);
        put(assetRef, src); // computes waveform peaks alongside
        return src;
    }

    /** Register an in-memory buffer (tests, recorded takes pre-upload). */
    void put(const std::string& assetRef, AudioSource src)
    {
        if (src != nullptr)
            peaks_[assetRef] = std::make_shared<const WaveformPeaks>(WaveformPeaks::compute(*src));
        cache_[assetRef] = std::move(src);
    }

    AudioSource get(const std::string& assetRef) const
    {
        auto it = cache_.find(assetRef);
        return it != cache_.end() ? it->second : nullptr;
    }

    /** Waveform peaks for drawing; nullptr while the asset is a placeholder. */
    PeaksPtr peaksFor(const std::string& assetRef) const
    {
        auto it = peaks_.find(assetRef);
        return it != peaks_.end() ? it->second : nullptr;
    }

    /** Drop entries no snapshot references anymore (refcount==1 means only
        the cache holds it). Call periodically from the message thread. */
    void evictUnreferenced()
    {
        for (auto it = cache_.begin(); it != cache_.end();)
        {
            if (it->second.use_count() == 1)
            {
                peaks_.erase(it->first);
                it = cache_.erase(it);
            }
            else ++it;
        }
    }

private:
    juce::AudioFormatManager formats_;
    std::map<std::string, AudioSource> cache_;
    std::map<std::string, PeaksPtr> peaks_;
};

} // namespace daw::engine
