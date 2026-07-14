// P0-E engine spike (PLAN.md §10, DEVELOPMENT.md P0-E)
//
// 1. Snapshot-swap RT pattern: message thread publishes immutable snapshots
//    via atomic pointer swap; a simulated RT thread consumes them lock-free.
//    Verifies no tearing and measures reader cost.
// 2. Device I/O: enumerate devices, report declared latencies/buffer sizes.
// 3. Plugin hosting: load Archetype Tim Henson X (VST3), enumerate params,
//    getState/setState round-trip with size + timing, offline processBlock.
//
// Console app; no audio is played out the speakers.

#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_audio_devices/juce_audio_devices.h>
#include <juce_events/juce_events.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <memory>
#include <thread>
#include <vector>

static int failures = 0;
static void check(bool cond, const char* label, const juce::String& detail = {})
{
    if (!cond) ++failures;
    std::printf("  [%s] %s%s%s\n", cond ? "PASS" : "FAIL", label,
                detail.isEmpty() ? "" : " — ", detail.toRawUTF8());
}

using Clock = std::chrono::steady_clock;
static double msSince(Clock::time_point t0)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

//==============================================================================
// 1. Snapshot swap: the §2.1 pattern in miniature
//==============================================================================
namespace snapshot_test
{
struct Snapshot
{
    uint64_t version = 0;
    std::vector<float> params;  // stand-in for the flattened playback graph
    uint64_t checksum = 0;      // to detect torn reads

    static uint64_t computeChecksum(uint64_t v, const std::vector<float>& p)
    {
        uint64_t h = v * 1469598103934665603ULL;
        for (float f : p) { uint32_t bits; memcpy(&bits, &f, 4); h = (h ^ bits) * 1099511628211ULL; }
        return h;
    }
};

void run()
{
    std::printf("\n=== 1. Snapshot-swap RT pattern ===\n");

    std::atomic<Snapshot*> current { nullptr };
    std::atomic<bool> done { false };
    std::atomic<uint64_t> tornReads { 0 }, reads { 0 }, staleGap { 0 };
    double maxReadNs = 0;

    // keep retired snapshots alive until the end (spike-grade GC: the real
    // engine returns them via a lock-free queue for message-thread deletion)
    std::vector<std::unique_ptr<Snapshot>> graveyard;
    graveyard.reserve(200001);

    auto first = std::make_unique<Snapshot>();
    first->params.assign(512, 0.0f);
    first->checksum = Snapshot::computeChecksum(0, first->params);
    current.store(first.get());
    graveyard.push_back(std::move(first));

    // "RT thread": tight loop, load-acquire, verify integrity, no locks
    std::thread rt([&] {
        uint64_t lastVersion = 0;
        while (!done.load(std::memory_order_acquire))
        {
            auto t0 = Clock::now();
            Snapshot* s = current.load(std::memory_order_acquire);
            uint64_t sum = Snapshot::computeChecksum(s->version, s->params);
            double ns = std::chrono::duration<double, std::nano>(Clock::now() - t0).count();
            if (ns > maxReadNs) maxReadNs = ns;
            if (sum != s->checksum) tornReads.fetch_add(1);
            if (s->version < lastVersion) staleGap.fetch_add(1); // went backwards?
            lastVersion = s->version;
            reads.fetch_add(1);
        }
    });

    // "message thread": publish 200k snapshot swaps as fast as possible
    auto t0 = Clock::now();
    constexpr uint64_t kSwaps = 200000;
    for (uint64_t v = 1; v <= kSwaps; ++v)
    {
        auto next = std::make_unique<Snapshot>();
        next->version = v;
        next->params.assign(512, (float) v);
        next->checksum = Snapshot::computeChecksum(v, next->params);
        current.store(next.get(), std::memory_order_release);
        graveyard.push_back(std::move(next));
    }
    double publishMs = msSince(t0);
    done.store(true, std::memory_order_release);
    rt.join();

    std::printf("  %llu swaps published in %.0f ms; RT side did %llu reads\n",
                (unsigned long long) kSwaps, publishMs, (unsigned long long) reads.load());
    std::printf("  max RT read+verify cost: %.0f ns (512-param snapshot)\n", maxReadNs);
    check(tornReads.load() == 0, "zero torn reads (atomic swap is sound)");
    check(staleGap.load() == 0, "versions never went backwards on RT side");
}
} // namespace snapshot_test

//==============================================================================
// 2. Device I/O enumeration
//==============================================================================
static void deviceReport()
{
    std::printf("\n=== 2. Audio device I/O (Core Audio) ===\n");
    juce::AudioDeviceManager dm;
    auto err = dm.initialiseWithDefaultDevices(2, 2);
    if (err.isNotEmpty())
        std::printf("  (default-device init: %s)\n", err.toRawUTF8());

    for (auto* type : dm.getAvailableDeviceTypes())
    {
        type->scanForDevices();
        for (auto& name : type->getDeviceNames(false))
            std::printf("  out: %s\n", name.toRawUTF8());
        for (auto& name : type->getDeviceNames(true))
            std::printf("  in:  %s\n", name.toRawUTF8());
    }

    if (auto* dev = dm.getCurrentAudioDevice())
    {
        std::printf("  current: %s @ %.0f Hz, buffer %d samples (%.2f ms)\n",
                    dev->getName().toRawUTF8(), dev->getCurrentSampleRate(),
                    dev->getCurrentBufferSizeSamples(),
                    1000.0 * dev->getCurrentBufferSizeSamples() / dev->getCurrentSampleRate());
        std::printf("  declared latency: in %d + out %d samples (round-trip ~%.2f ms before converters)\n",
                    dev->getInputLatencyInSamples(), dev->getOutputLatencyInSamples(),
                    1000.0 * (dev->getInputLatencyInSamples() + dev->getOutputLatencyInSamples())
                        / dev->getCurrentSampleRate());
        juce::String sizes;
        for (auto s : dev->getAvailableBufferSizes()) sizes << s << " ";
        std::printf("  available buffer sizes: %s\n", sizes.toRawUTF8());
        check(true, "device layer initialises and reports latency");
    }
    else
        check(false, "no audio device available");

    dm.closeAudioDevice();
}

//==============================================================================
// 3. Plugin hosting: Archetype Tim Henson X
//==============================================================================
static void pluginTest()
{
    std::printf("\n=== 3. VST3 hosting: Archetype Tim Henson X ===\n");

    juce::AudioPluginFormatManager fm;
    fm.addDefaultFormats();

    const juce::File vst3 ("/Library/Audio/Plug-Ins/VST3/Archetype Tim Henson X.vst3");
    check(vst3.exists(), "plugin bundle present", vst3.getFullPathName());
    if (!vst3.exists()) return;

    juce::OwnedArray<juce::PluginDescription> descs;
    auto t0 = Clock::now();
    for (auto* format : fm.getFormats())
        if (format->getName() == "VST3")
            format->findAllTypesForFile(descs, vst3.getFullPathName());
    std::printf("  scan of bundle took %.0f ms, %d type(s) found\n", msSince(t0), descs.size());
    check(descs.size() > 0, "VST3 scan found plugin type(s)");
    if (descs.isEmpty()) return;

    auto& desc = *descs[0];
    std::printf("  descriptor: %s | %s | %s\n", desc.name.toRawUTF8(),
                desc.manufacturerName.toRawUTF8(), desc.version.toRawUTF8());

    constexpr double kRate = 48000.0;
    constexpr int kBlock = 512;

    t0 = Clock::now();
    juce::String error;
    auto instance = fm.createPluginInstance(desc, kRate, kBlock, error);
    double loadMs = msSince(t0);
    check(instance != nullptr, "instance created (iLok license honored in host process)",
          instance ? juce::String(loadMs, 0) + " ms" : error);
    if (instance == nullptr) return;

    // --- parameters -------------------------------------------------------
    auto& params = instance->getParameters();
    std::printf("  exposed numeric params: %d\n", params.size());
    int shown = 0;
    for (auto* p : params)
    {
        if (shown++ >= 6) break;
        std::printf("    [%d] %s = %.3f\n", p->getParameterIndex(),
                    p->getName(48).toRawUTF8(), p->getValue());
    }
    check(params.size() > 0, "numeric params enumerated (CRDT-sync surface exists)");

    // --- state blob round-trip (§5.2) --------------------------------------
    instance->prepareToPlay(kRate, kBlock);

    // VST3: host param edits hit the edit controller; they reach the
    // processor (whose state getState captures) as queued parameter changes
    // on the next processBlock. Pump both directions before capturing.
    auto settle = [&] {
        juce::AudioBuffer<float> silent (juce::jmax(1, juce::jmax(instance->getTotalNumInputChannels(),
                                                                  instance->getTotalNumOutputChannels())), kBlock);
        juce::MidiBuffer noMidi;
        for (int i = 0; i < 4; ++i)
        {
            silent.clear();
            instance->processBlock(silent, noMidi);
            juce::MessageManager::getInstance()->runDispatchLoopUntil(25);
        }
    };

    juce::MemoryBlock blobA;
    t0 = Clock::now();
    instance->getStateInformation(blobA);
    double captureMs = msSince(t0);
    std::printf("  getState: %.1f KB in %.1f ms\n", blobA.getSize() / 1024.0, captureMs);
    check(blobA.getSize() > 0, "state blob captured");

    // mutate a param, capture again, expect the blob to change
    juce::AudioProcessorParameter* target = nullptr;
    for (auto* p : params)
        if (p->isAutomatable()) { target = p; break; }

    float before = 0, mutated = 0;
    juce::MemoryBlock blobB;
    if (target != nullptr)
    {
        before = target->getValue();
        mutated = before < 0.5f ? before + 0.37f : before - 0.37f;
        target->setValue(mutated);
        settle();
        instance->getStateInformation(blobB);
        std::printf("  param '%s': %.3f -> %.3f; blob %s after mutation\n",
                    target->getName(48).toRawUTF8(), before, mutated,
                    blobB == blobA ? "UNCHANGED" : "changed");
        check(blobB != blobA, "blob reflects param change (params are a subset of blob)");

        // restore blob A; the param must revert => setState round-trips
        t0 = Clock::now();
        instance->setStateInformation(blobA.getData(), (int) blobA.getSize());
        double restoreMs = msSince(t0);
        settle(); // let controller/processor sync the restored state
        float after = target->getValue();
        std::printf("  setState took %.1f ms; param now %.3f (expected %.3f)\n",
                    restoreMs, after, before);
        check(std::abs(after - before) < 1e-3f, "getState/setState round-trip restores state");

        // capture cost repeatability (debounce policy input, §5.2)
        t0 = Clock::now();
        for (int i = 0; i < 10; ++i) { juce::MemoryBlock tmp; instance->getStateInformation(tmp); }
        std::printf("  repeated capture: %.1f ms avg over 10 captures\n", msSince(t0) / 10.0);
    }
    else
        check(false, "no automatable param found to mutate");

    // --- offline processBlock (proves DSP runs in our host) ----------------
    const int inCh  = juce::jmax(1, instance->getTotalNumInputChannels());
    const int outCh = juce::jmax(1, instance->getTotalNumOutputChannels());
    juce::AudioBuffer<float> buf (juce::jmax(inCh, outCh), kBlock);
    juce::MidiBuffer midi;

    double totalMs = 0; bool finite = true; float peak = 0;
    for (int block = 0; block < 100; ++block)
    {
        for (int ch = 0; ch < buf.getNumChannels(); ++ch)
            for (int i = 0; i < kBlock; ++i)
                buf.setSample(ch, i, 0.25f * std::sin(2.0 * juce::MathConstants<double>::pi
                                                      * 220.0 * (block * kBlock + i) / kRate));
        t0 = Clock::now();
        instance->processBlock(buf, midi);
        totalMs += msSince(t0);
        for (int ch = 0; ch < outCh; ++ch)
            for (int i = 0; i < kBlock; ++i)
            {
                float v = buf.getSample(ch, i);
                if (!std::isfinite(v)) finite = false;
                peak = juce::jmax(peak, std::abs(v));
            }
    }
    const double blockBudgetMs = 1000.0 * kBlock / kRate;
    std::printf("  processBlock: %.3f ms avg (budget %.2f ms @ %d/%0.f) — %.1f%% of budget, peak out %.3f\n",
                totalMs / 100.0, blockBudgetMs, kBlock, kRate,
                100.0 * (totalMs / 100.0) / blockBudgetMs, peak);
    check(finite, "output is finite (no NaN/inf)");
    check(peak > 0.0001f, "plugin produces non-silent output from sine input");
    check(totalMs / 100.0 < blockBudgetMs, "avg DSP cost fits RT budget at 512 samples");

    std::printf("  reported plugin latency: %d samples (PDC input)\n", instance->getLatencySamples());
    instance->releaseResources();
}

//==============================================================================
int main()
{
    juce::ScopedJuceInitialiser_GUI juceInit; // message loop + GUI plumbing for hosting

    std::printf("P0-E Engine Spike — JUCE %s\n", juce::SystemStats::getJUCEVersion().toRawUTF8());

    snapshot_test::run();
    deviceReport();
    pluginTest();

    std::printf("\n%s\n", failures == 0 ? "ALL CHECKS PASSED" : "SOME CHECKS FAILED");
    return failures == 0 ? 0 : 1;
}
