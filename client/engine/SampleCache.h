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
        cache_[assetRef] = src;
        return src;
    }

    /** Register an in-memory buffer (tests, recorded takes pre-upload). */
    void put(const std::string& assetRef, AudioSource src) { cache_[assetRef] = std::move(src); }

    AudioSource get(const std::string& assetRef) const
    {
        auto it = cache_.find(assetRef);
        return it != cache_.end() ? it->second : nullptr;
    }

    /** Drop entries no snapshot references anymore (refcount==1 means only
        the cache holds it). Call periodically from the message thread. */
    void evictUnreferenced()
    {
        for (auto it = cache_.begin(); it != cache_.end();)
            it = (it->second.use_count() == 1) ? cache_.erase(it) : std::next(it);
    }

private:
    juce::AudioFormatManager formats_;
    std::map<std::string, AudioSource> cache_;
};

} // namespace daw::engine
