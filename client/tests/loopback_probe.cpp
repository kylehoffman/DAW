// P3 exit criterion: loopback alignment within ±1 ms.
//
// Physical setup: interface line-out L patched to input 2 (Scarlett Solo).
// We emit a click train on the left output at known sample positions,
// record the input, and measure the true output->input round-trip. The §4.2
// compensation shifts recorded clips back by the device's REPORTED
// in+out latency, so the residual (measured − reported) is exactly the
// alignment error a recorded take would have. |residual| ≤ 1 ms = PASS.
//
// Usage: loopback_probe [seconds]

#include <juce_audio_devices/juce_audio_devices.h>
#include <cmath>
#include <cstdio>
#include <thread>
#include <vector>

struct LoopbackCallback : juce::AudioIODeviceCallback
{
    double sampleRate = 48000;
    int64_t clock = 0;                    // output samples elapsed
    std::vector<int64_t> emitTimes;       // when each click started (output clock)
    std::vector<float> recording;         // full input capture (both ch summed)
    static constexpr int kClickLen = 32;  // ~0.7 ms burst
    static constexpr double kClickGap = 0.5; // seconds between clicks

    void audioDeviceIOCallbackWithContext(const float* const* inputs, int numInputs,
                                          float* const* outputs, int numOutputs,
                                          int numSamples,
                                          const juce::AudioIODeviceCallbackContext&) override
    {
        // record input (input 2 = index 1 when present)
        const float* in = numInputs > 1 && inputs[1] != nullptr ? inputs[1]
                        : numInputs > 0 ? inputs[0] : nullptr;
        for (int i = 0; i < numSamples; ++i)
            recording.push_back(in != nullptr ? in[i] : 0.0f);

        // emit the click train on the left output
        const int64_t gap = (int64_t) (sampleRate * kClickGap);
        for (int ch = 0; ch < numOutputs; ++ch)
            if (outputs[ch] != nullptr) juce::FloatVectorOperations::clear(outputs[ch], numSamples);
        for (int i = 0; i < numSamples; ++i)
        {
            const int64_t t = clock + i;
            const int64_t sinceClick = t % gap;
            if (sinceClick == 0) emitTimes.push_back(t);
            if (sinceClick < kClickLen && numOutputs > 0 && outputs[0] != nullptr)
                outputs[0][i] = (sinceClick % 2 == 0) ? 0.8f : -0.8f; // square burst
        }
        clock += numSamples;
    }
    void audioDeviceAboutToStart(juce::AudioIODevice* d) override
    {
        sampleRate = d->getCurrentSampleRate();
        recording.reserve((size_t) (sampleRate * 12));
    }
    void audioDeviceStopped() override {}
};

int main(int argc, char** argv)
{
    juce::ScopedJuceInitialiser_GUI init;
    const int seconds = argc > 1 ? atoi(argv[1]) : 6;

    juce::AudioDeviceManager adm;
    const auto err = adm.initialiseWithDefaultDevices(2, 2);
    if (err.isNotEmpty()) { std::printf("device init FAILED: %s\n", err.toRawUTF8()); return 1; }
    auto* dev = adm.getCurrentAudioDevice();
    const double sr = dev->getCurrentSampleRate();
    const int inLat = dev->getInputLatencyInSamples();
    const int outLat = dev->getOutputLatencyInSamples();
    const int reported = inLat + outLat;

    std::printf("device:      %s @ %.0f Hz, buffer %d\n", dev->getName().toRawUTF8(),
                sr, dev->getCurrentBufferSizeSamples());
    std::printf("reported:    in %d + out %d = %d samples (%.2f ms)\n",
                inLat, outLat, reported, 1000.0 * reported / sr);
    std::printf("emitting click train on OUT L, listening on input 2 for %d s...\n\n", seconds);

    LoopbackCallback cb;
    adm.addAudioCallback(&cb);
    std::this_thread::sleep_for(std::chrono::seconds(seconds));
    adm.removeAudioCallback(&cb);

    // signal sanity
    float peak = 0;
    for (float v : cb.recording) peak = std::max(peak, std::abs(v));
    std::printf("captured %zu samples, input peak %.4f (%.1f dBFS)\n",
                cb.recording.size(), peak, juce::Decibels::gainToDecibels(peak));
    if (peak < 0.01f)
    {
        std::printf("\n[FAIL] no loopback signal detected — check the patch cable and\n"
                    "       the Scarlett's input 2 gain knob (needs some gain, INST off)\n");
        return 1;
    }

    // measure each click: first threshold crossing after its emit time
    const float threshold = peak * 0.4f;
    std::vector<int64_t> measurements;
    for (const int64_t emit : cb.emitTimes)
    {
        const int64_t searchEnd = juce::jmin((int64_t) cb.recording.size(),
                                             emit + (int64_t) (sr * 0.4));
        for (int64_t i = emit; i < searchEnd; ++i)
            if (std::abs(cb.recording[(size_t) i]) > threshold)
            {
                measurements.push_back(i - emit);
                break;
            }
    }
    if (measurements.size() < 3)
    {
        std::printf("[FAIL] too few clicks measured (%zu)\n", measurements.size());
        return 1;
    }
    // drop the first (device still settling), take the median of the rest
    measurements.erase(measurements.begin());
    std::sort(measurements.begin(), measurements.end());
    const int64_t measured = measurements[measurements.size() / 2];
    const int64_t spread = measurements.back() - measurements.front();
    const int64_t residual = measured - reported;

    std::printf("\nclicks measured:   %zu\n", measurements.size());
    std::printf("measured RT:       %lld samples (%.2f ms), spread %lld\n",
                (long long) measured, 1000.0 * (double) measured / sr, (long long) spread);
    std::printf("reported RT:       %d samples (%.2f ms)\n", reported, 1000.0 * reported / sr);
    std::printf("residual error:    %lld samples (%.3f ms)\n",
                (long long) residual, 1000.0 * (double) residual / sr);
    std::printf("→ a recorded take, after §4.2 compensation, lands %.3f ms %s\n",
                std::abs(1000.0 * (double) residual / sr),
                residual > 0 ? "late" : "early");

    const bool pass = std::abs((double) residual) <= sr / 1000.0; // ±1 ms
    std::printf("\n[%s] loopback alignment within ±1 ms (P3 exit criterion)\n",
                pass ? "PASS" : "FAIL");
    if (!pass)
        std::printf("      -> compensation should use measured calibration: store %lld as\n"
                    "         a per-device offset in SystemConfig (audioDevice calibration)\n",
                    (long long) residual);
    return pass ? 0 : 1;
}
