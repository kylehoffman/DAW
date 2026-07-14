// P3 recording tests, headless: capture correctness through the RT FIFO ->
// writer-thread -> WAV path, RT-safety of captureBlock, and the §4.2 latency
// compensation math. Real-device capture is exercised by scarlett_probe.

#include "../engine/Recorder.h"
#include <cmath>
#include <cstdio>

using namespace daw::engine;

static int failures = 0;
static void check(bool cond, const char* label, const std::string& detail = {})
{
    if (!cond) ++failures;
    std::printf("  [%s] %s%s%s\n", cond ? "PASS" : "FAIL", label,
                detail.empty() ? "" : " — ", detail.c_str());
}

// alloc trap (same pattern as engine_tests)
static thread_local bool tlTrapArmed = false;
static std::atomic<uint64_t> gTrapped { 0 };
void* operator new(std::size_t size)
{
    if (tlTrapArmed) gTrapped.fetch_add(1, std::memory_order_relaxed);
    if (void* p = std::malloc(size)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept
{
    if (tlTrapArmed) gTrapped.fetch_add(1, std::memory_order_relaxed);
    std::free(p);
}
void operator delete(void* p, std::size_t) noexcept { operator delete(p); }

int main()
{
    std::printf("P3 recording tests (synthetic input)\n");
    const juce::File dir = juce::File::getSpecialLocation(juce::File::tempDirectory)
                               .getChildFile("daw-recording-tests");
    dir.createDirectory();

    // ---- 1. capture correctness: sine in == sine out --------------------------
    {
        const double sr = 48000.0;
        const int block = 128, blocks = 400; // ~1.07 s
        Recorder rec;
        check(rec.start(dir.getChildFile("take1.wav"), sr, 2, 96000), "recorder starts");

        std::vector<float> l((size_t) block), r((size_t) block);
        const float* ins[2] = { l.data(), r.data() };
        int64_t n = 0;
        gTrapped.store(0);
        for (int b = 0; b < blocks; ++b)
        {
            for (int i = 0; i < block; ++i, ++n)
            {
                l[(size_t) i] = std::sin(2.0 * juce::MathConstants<double>::pi * 440.0 * n / sr) * 0.5;
                r[(size_t) i] = (float) n / 1e6f; // ramp on the right channel
            }
            tlTrapArmed = true;
            rec.captureBlock(ins, 2, block); // the RT hook, trap armed
            tlTrapArmed = false;
        }
        const auto take = rec.stop();

        check(gTrapped.load() == 0, "captureBlock allocates nothing (RT-safe)",
              std::to_string(gTrapped.load()) + " trapped");
        check(rec.overruns() == 0, "no FIFO overruns");
        check(take.lengthSamples == blocks * block, "every sample written",
              std::to_string(take.lengthSamples));

        juce::AudioFormatManager fm;
        fm.registerBasicFormats();
        std::unique_ptr<juce::AudioFormatReader> reader(fm.createReaderFor(take.file));
        check(reader != nullptr && (int64_t) reader->lengthInSamples == take.lengthSamples
                  && reader->numChannels == 2 && reader->sampleRate == sr,
              "WAV metadata correct");
        if (reader != nullptr)
        {
            juce::AudioBuffer<float> read(2, (int) reader->lengthInSamples);
            reader->read(&read, 0, (int) reader->lengthInSamples, 0, true, true);
            double maxErr = 0;
            for (int i = 0; i < read.getNumSamples(); ++i)
            {
                const double want = std::sin(2.0 * juce::MathConstants<double>::pi * 440.0 * i / sr) * 0.5;
                maxErr = std::max(maxErr, std::abs(read.getSample(0, i) - want));
            }
            check(maxErr < 2e-4, "sine content sample-accurate (24-bit tolerance)",
                  "maxErr=" + std::to_string(maxErr));
            check(std::abs(read.getSample(1, 100000 % read.getNumSamples())
                           - (float) (100000 % read.getNumSamples()) / 1e6f) < 2e-4,
                  "channels independent (ramp on R)");
        }
    }

    // ---- 2. mono input fans to both channels ----------------------------------
    {
        Recorder rec;
        rec.start(dir.getChildFile("take2.wav"), 48000.0, 2, 0);
        std::vector<float> mono(64, 0.25f);
        const float* ins[1] = { mono.data() };
        rec.captureBlock(ins, 1, 64); // 1 hardware input, stereo take
        const auto take = rec.stop();
        juce::AudioFormatManager fm;
        fm.registerBasicFormats();
        std::unique_ptr<juce::AudioFormatReader> reader(fm.createReaderFor(take.file));
        juce::AudioBuffer<float> read(2, 64);
        reader->read(&read, 0, 64, 0, true, true);
        check(std::abs(read.getSample(0, 10) - 0.25f) < 2e-4
                  && std::abs(read.getSample(1, 10) - 0.25f) < 2e-4,
              "single hardware input duplicated to both take channels");
    }

    // ---- 3. latency compensation math (§4.2) -----------------------------------
    check(compensatedClipStart(48000, 128, 256) == 48000 - 384,
          "clip shifts back by reported input+output latency");
    check(compensatedClipStart(100, 128, 256) == 0, "compensation clamps at 0");

    std::printf("\n%s\n", failures == 0 ? "ALL CHECKS PASSED" : "SOME CHECKS FAILED");
    return failures == 0 ? 0 : 1;
}
