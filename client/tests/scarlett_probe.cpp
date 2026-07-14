// P3 real-device probe: opens the Scarlett Solo (or default device), reports
// sample rate / buffer / reported latencies (§4.2 numbers the compensation
// uses), records a few seconds through the actual hardware input (guitar on
// input 2), and writes the take + stats.
//
// Run from a terminal; macOS will prompt for microphone access on first run.
// Usage: scarlett_probe [seconds] [outFile]

#include "../engine/Recorder.h"
#include <juce_audio_devices/juce_audio_devices.h>
#include <cstdio>
#include <thread>

using namespace daw::engine;

struct CaptureCallback : juce::AudioIODeviceCallback
{
    Recorder& rec;
    std::atomic<float> peakIn { 0 };
    std::atomic<double> sumSquares { 0 };
    std::atomic<uint64_t> samplesSeen { 0 };

    explicit CaptureCallback(Recorder& r) : rec(r) {}

    void audioDeviceIOCallbackWithContext(const float* const* inputs, int numInputs,
                                          float* const* outputs, int numOutputs,
                                          int numSamples,
                                          const juce::AudioIODeviceCallbackContext&) override
    {
        rec.captureBlock(inputs, numInputs, numSamples);
        float peak = peakIn.load(std::memory_order_relaxed);
        double ss = 0;
        for (int ch = 0; ch < numInputs; ++ch)
            if (inputs[ch] != nullptr)
                for (int i = 0; i < numSamples; ++i)
                {
                    const float v = std::abs(inputs[ch][i]);
                    peak = std::max(peak, v);
                    ss += (double) v * v;
                }
        peakIn.store(peak, std::memory_order_relaxed);
        sumSquares.store(sumSquares.load(std::memory_order_relaxed) + ss, std::memory_order_relaxed);
        samplesSeen.fetch_add((uint64_t) (numSamples * std::max(1, numInputs)), std::memory_order_relaxed);
        for (int ch = 0; ch < numOutputs; ++ch) // silence out
            if (outputs[ch] != nullptr) juce::FloatVectorOperations::clear(outputs[ch], numSamples);
    }
    void audioDeviceAboutToStart(juce::AudioIODevice*) override {}
    void audioDeviceStopped() override {}
};

int main(int argc, char** argv)
{
    juce::ScopedJuceInitialiser_GUI init; // message manager for device manager
    const int seconds = argc > 1 ? atoi(argv[1]) : 3;
    const juce::File out = juce::File(argc > 2 ? juce::String(argv[2])
        : juce::File::getSpecialLocation(juce::File::tempDirectory)
              .getChildFile("scarlett-take.wav").getFullPathName());

    juce::AudioDeviceManager adm;
    const juce::String err = adm.initialiseWithDefaultDevices(2, 2);
    if (err.isNotEmpty()) { std::printf("device init FAILED: %s\n", err.toRawUTF8()); return 1; }

    auto* device = adm.getCurrentAudioDevice();
    if (device == nullptr) { std::printf("no audio device\n"); return 1; }

    const double sr = device->getCurrentSampleRate();
    const int buf = device->getCurrentBufferSizeSamples();
    const int inLat = device->getInputLatencyInSamples();
    const int outLat = device->getOutputLatencyInSamples();
    std::printf("device:           %s (%s)\n", device->getName().toRawUTF8(),
                device->getTypeName().toRawUTF8());
    std::printf("sample rate:      %.0f Hz\n", sr);
    std::printf("buffer size:      %d samples (%.2f ms)\n", buf, 1000.0 * buf / sr);
    std::printf("reported in-lat:  %d samples (%.2f ms)\n", inLat, 1000.0 * inLat / sr);
    std::printf("reported out-lat: %d samples (%.2f ms)\n", outLat, 1000.0 * outLat / sr);
    std::printf("round-trip (rep): %d samples (%.2f ms)\n", inLat + outLat,
                1000.0 * (inLat + outLat) / sr);
    std::printf("active inputs:    %d\n", device->getActiveInputChannels().countNumberOfSetBits());
    std::printf("§4.2 compensation: clip start shifts back %d samples\n\n", inLat + outLat);

    Recorder rec;
    CaptureCallback cb(rec);
    if (!rec.start(out, sr, 2, 0)) { std::printf("recorder start FAILED\n"); return 1; }
    adm.addAudioCallback(&cb);
    std::printf("recording %d s from hardware inputs (input 2 = guitar)...\n", seconds);
    std::this_thread::sleep_for(std::chrono::seconds(seconds));
    adm.removeAudioCallback(&cb);
    const auto take = rec.stop();

    const double rms = cb.samplesSeen.load() > 0
        ? std::sqrt(cb.sumSquares.load() / (double) cb.samplesSeen.load()) : 0.0;
    std::printf("\ntake:     %s\n", take.file.getFullPathName().toRawUTF8());
    std::printf("length:   %lld samples (%.2f s)\n", (long long) take.lengthSamples,
                (double) take.lengthSamples / sr);
    std::printf("peak in:  %.4f (%.1f dBFS)\n", cb.peakIn.load(),
                juce::Decibels::gainToDecibels(cb.peakIn.load()));
    std::printf("rms in:   %.5f (%.1f dBFS)\n", rms, juce::Decibels::gainToDecibels((float) rms));
    std::printf("overruns: %llu\n", (unsigned long long) rec.overruns());

    const bool lengthOk = std::abs((double) take.lengthSamples - sr * seconds) < sr * 0.25;
    const bool gotSignal = cb.peakIn.load() > 1e-5f; // anything above dead-silence
    std::printf("\n[%s] capture length within tolerance\n", lengthOk ? "PASS" : "FAIL");
    std::printf("[%s] hardware input delivered signal (peak > -100 dBFS)\n",
                gotSignal ? "PASS" : "WARN");
    std::printf("[%s] zero FIFO overruns\n", rec.overruns() == 0 ? "PASS" : "FAIL");
    return lengthOk && rec.overruns() == 0 ? 0 : 1;
}
