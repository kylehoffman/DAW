// Offline faster-than-real-time render engine (P5 §5.3/§6 — the one
// mechanism under freeze, auto-stems, and export).
//
// Design rule: offline output must be BIT-IDENTICAL to live playback. So
// this does not reimplement any DSP — it owns a private Engine + private
// SnapshotExchange and drives the exact RT render path, just unpaced (no
// device callback, as fast as the CPU/sandboxes go).
//
// Latency handling: with linear-routing PDC the whole mix is uniformly
// `maxChainLatency` samples late. The renderer primes the pipeline with
// (maxChainLatency + preroll) samples before the requested range and drops
// them, so output sample 0 is exactly timeline sample `start`. Preroll
// additionally lets time-dependent plugins (reverbs, compressors) warm up.
//
// Threading: run on a worker thread. Plugin chains must resolve to
// processors dedicated to this render — never the live engine's proxies
// (one SHM ring per sandbox instance; two drivers would interleave).
#pragma once

#include "Compiler.h"
#include "Engine.h"
#include <juce_audio_formats/juce_audio_formats.h>

namespace daw::engine
{

class OfflineRenderer
{
public:
    struct Result
    {
        bool ok = false;
        int64_t samplesRendered = 0;
        double wallSeconds = 0;
        double speedFactor = 0; // rendered-duration / wall-time
        juce::String error;
    };

    explicit OfflineRenderer(SampleCache& cache) : cache_(cache) {}

    /** Processors for this render's chains (dedicated instances only). */
    std::function<RtProcessor*(const std::string& slotId)> resolveProcessor;
    std::function<int(const std::string& slotId)> resolveLatency;

    /** Render [start, start+length) of the timeline into `out` (resized to
        2 x length). Worker thread; unpaced. */
    Result renderToBuffer(const ProjectModel& model, int64_t start, int64_t length,
                          juce::AudioBuffer<float>& out,
                          int blockSize = 512, int64_t prerollSamples = 0)
    {
        Result result;
        if (length <= 0 || blockSize <= 0 || blockSize > Engine::kMaxBlock)
        {
            result.error = "bad args";
            return result;
        }
        const auto t0 = juce::Time::getHighResolutionTicks();

        // private pipeline: nothing here touches the live engine
        SnapshotExchange exchange;
        Engine engine(exchange);
        Compiler compiler(cache_, exchange);
        compiler.resolveProcessor = resolveProcessor;
        compiler.resolveLatency = resolveLatency;

        ProjectModel offlineModel = model;
        offlineModel.loopEnabled = false; // offline renders the range linearly
        compiler.compileAndPublish(offlineModel);

        // Timeline sample t emerges from the pipeline `chainLatency` samples
        // late (uniform, thanks to PDC). Feed from (start - preroll) and
        // discard (preroll + chainLatency) output samples: output index 0 is
        // then exactly timeline `start`. The preroll additionally warms up
        // time-dependent plugins; the latency discard must NOT shift the
        // input, only the output.
        const int64_t pre = std::max<int64_t>(0, prerollSamples);
        const int64_t discard = pre + compiler.lastMaxChainLatency();

        out.setSize(2, (int) length, false, false, true);
        out.clear();
        std::vector<float> l((size_t) blockSize), r((size_t) blockSize);
        float* block[2] = { l.data(), r.data() };

        engine.transport().playing = true;
        engine.transport().seek(start - pre);

        int64_t produced = -discard; // negative while priming
        while (produced < length)
        {
            engine.render(block, 2, blockSize);

            // copy the part of this block that overlaps [0, length)
            for (int i = 0; i < blockSize; ++i)
            {
                const int64_t idx = produced + i;
                if (idx >= 0 && idx < length)
                {
                    out.setSample(0, (int) idx, l[(size_t) i]);
                    out.setSample(1, (int) idx, r[(size_t) i]);
                }
            }
            produced += blockSize;
        }
        engine.transport().playing = false;
        exchange.rtStopped();

        result.ok = true;
        result.samplesRendered = length;
        result.wallSeconds = juce::Time::highResolutionTicksToSeconds(
            juce::Time::getHighResolutionTicks() - t0);
        result.speedFactor = ((double) length / model.sampleRate)
                             / std::max(1e-9, result.wallSeconds);
        return result;
    }

    /** Render straight to a WAV file (16/24/32-bit int, or 32f via depth 0). */
    Result renderToWav(const ProjectModel& model, int64_t start, int64_t length,
                       const juce::File& file, int bitDepth = 24,
                       int blockSize = 512, int64_t prerollSamples = 0)
    {
        juce::AudioBuffer<float> buffer;
        Result result = renderToBuffer(model, start, length, buffer, blockSize, prerollSamples);
        if (!result.ok) return result;

        file.deleteFile();
        auto stream = file.createOutputStream();
        if (stream == nullptr)
        {
            result.ok = false;
            result.error = "cannot open output file";
            return result;
        }
        juce::WavAudioFormat wav;
        const bool floatFile = bitDepth == 0;
        std::unique_ptr<juce::AudioFormatWriter> writer(wav.createWriterFor(
            stream.release(), model.sampleRate, 2, floatFile ? 32 : bitDepth, {}, 0));
        if (writer == nullptr)
        {
            result.ok = false;
            result.error = "cannot create WAV writer";
            return result;
        }
        writer->writeFromAudioSampleBuffer(buffer, 0, buffer.getNumSamples());
        return result;
    }

private:
    SampleCache& cache_;
};

} // namespace daw::engine
