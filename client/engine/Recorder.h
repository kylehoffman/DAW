// Input capture: RT callback -> lock-free FIFO -> writer thread -> WAV.
//
// RT rules match the render path: captureBlock() does no allocation, no
// locks, no syscalls — it copies input samples into a preallocated ring and
// bumps the FIFO. The writer thread drains to disk. Overruns (writer too
// slow) are counted, never blocked on.
#pragma once

#include <juce_audio_formats/juce_audio_formats.h>
#include <atomic>
#include <thread>

namespace daw::engine
{

class Recorder
{
public:
    static constexpr int kRingSeconds = 8; // generous; writer drains far faster

    struct Take
    {
        juce::File file;
        int64_t lengthSamples = 0;
        int64_t punchInSample = 0;   // transport position at start
        double sampleRate = 0;
        int numChannels = 0;
    };

    ~Recorder() { if (recording()) stop(); }

    bool recording() const { return recording_.load(std::memory_order_acquire); }

    /** Message thread. Starts capturing at the given transport position. */
    bool start(const juce::File& file, double sampleRate, int numChannels,
               int64_t punchInSample)
    {
        if (recording()) return false;
        numChannels_ = juce::jmax(1, numChannels);
        const int ringSamples = (int) (sampleRate * kRingSeconds);
        ring_.setSize(numChannels_, ringSamples, false, false, true);
        fifo_ = std::make_unique<juce::AbstractFifo>(ringSamples);
        overruns_.store(0);
        captured_.store(0);

        file.deleteFile();
        auto out = file.createOutputStream();
        if (out == nullptr) return false;
        juce::WavAudioFormat wav;
        writer_.reset(wav.createWriterFor(out.release(), sampleRate,
                                          (unsigned) numChannels_, 24, {}, 0));
        if (writer_ == nullptr) return false;

        take_ = { file, 0, punchInSample, sampleRate, numChannels_ };
        stopWriter_.store(false, std::memory_order_release);
        writerThread_ = std::thread([this] { writerLoop(); });
        recording_.store(true, std::memory_order_release);
        return true;
    }

    /** RT thread. Copy this callback's input into the ring. RT-safe. */
    void captureBlock(const float* const* inputs, int numInputs, int numSamples)
    {
        if (!recording() || fifo_ == nullptr || numInputs <= 0) return;
        int s1, n1, s2, n2;
        fifo_->prepareToWrite(numSamples, s1, n1, s2, n2);
        if (n1 + n2 < numSamples)
            overruns_.fetch_add(1, std::memory_order_relaxed); // count, never block
        for (int ch = 0; ch < numChannels_; ++ch)
        {
            const float* src = inputs[juce::jmin(ch, numInputs - 1)]; // mono in -> both
            if (src == nullptr) continue;
            if (n1 > 0) ring_.copyFrom(ch, s1, src, n1);
            if (n2 > 0) ring_.copyFrom(ch, s2, src + n1, n2);
        }
        fifo_->finishedWrite(n1 + n2);
        captured_.fetch_add((uint64_t) (n1 + n2), std::memory_order_relaxed);
    }

    /** Message thread. Stops, drains, closes the file; returns the take. */
    Take stop()
    {
        recording_.store(false, std::memory_order_release);
        stopWriter_.store(true, std::memory_order_release);
        if (writerThread_.joinable()) writerThread_.join();
        writer_.reset(); // flushes WAV header
        take_.lengthSamples = (int64_t) written_;
        written_ = 0;
        return take_;
    }

    uint64_t overruns() const { return overruns_.load(); }

private:
    void writerLoop()
    {
        std::vector<const float*> chans((size_t) numChannels_);
        for (;;)
        {
            const bool stopping = stopWriter_.load(std::memory_order_acquire);
            int s1, n1, s2, n2;
            fifo_->prepareToRead(fifo_->getNumReady(), s1, n1, s2, n2);
            for (const auto [start, num] : { std::pair(s1, n1), std::pair(s2, n2) })
            {
                if (num <= 0) continue;
                for (int ch = 0; ch < numChannels_; ++ch)
                    chans[(size_t) ch] = ring_.getReadPointer(ch, start);
                writer_->writeFromFloatArrays(chans.data(), numChannels_, num);
                written_ += (uint64_t) num;
            }
            fifo_->finishedRead(n1 + n2);
            if (stopping && fifo_->getNumReady() == 0) return;
            if (n1 + n2 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }

    juce::AudioBuffer<float> ring_;
    std::unique_ptr<juce::AbstractFifo> fifo_;
    std::unique_ptr<juce::AudioFormatWriter> writer_;
    std::thread writerThread_;
    std::atomic<bool> recording_ { false }, stopWriter_ { false };
    std::atomic<uint64_t> overruns_ { 0 }, captured_ { 0 };
    uint64_t written_ = 0;
    int numChannels_ = 0;
    Take take_;
};

/** §4.2 recording latency compensation: recorded material reaches the file
    late by the device's reported input+output latency; shift it back. */
inline int64_t compensatedClipStart(int64_t punchInSample,
                                    int inputLatencySamples,
                                    int outputLatencySamples)
{
    return std::max<int64_t>(0,
        punchInSample - (int64_t) inputLatencySamples - (int64_t) outputLatencySamples);
}

} // namespace daw::engine
