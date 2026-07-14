// P4 exit criterion: a 50-instance session stays within the callback budget.
// 50 tracks, each with one clip and one sandboxed TestGain instance (50 real
// child processes), rendered at 44.1 kHz / 512 (budget 11.61 ms/block) while
// a param edit storm hammers the control channels from the message thread.
//
// Usage: budget_bench <plugin_host> <TestGain.vst3> [instances] [blocks]

#include "../plugins/PluginProxy.h"
#include "../engine/Compiler.h"
#include "../engine/Engine.h"
#include <juce_events/juce_events.h>
#include <algorithm>
#include <cstdio>
#include <thread>

using namespace daw;
using namespace daw::engine;

int main(int argc, char** argv)
{
    if (argc < 3) { std::printf("usage: budget_bench <plugin_host> <TestGain.vst3> [n] [blocks]\n"); return 2; }
    juce::ScopedJuceInitialiser_GUI init;
    const juce::File hostBin { juce::String(argv[1]) };
    const juce::String bundle { argv[2] };
    const int instances = argc > 3 ? atoi(argv[3]) : 50;
    const int blocks = argc > 4 ? atoi(argv[4]) : 500;
    const double sr = 44100.0;
    const int blockSize = 512;
    const double budgetMs = 1000.0 * blockSize / sr;

    std::printf("P4 budget bench: %d sandboxed instances, %d blocks @ %.0f/%d (budget %.2f ms)\n",
                instances, blocks, sr, blockSize, budgetMs);

    // launch the sandboxes (sequential; prints progress every 10)
    std::vector<std::unique_ptr<plugins::PluginProxy>> proxies;
    for (int i = 0; i < instances; ++i)
    {
        auto p = std::make_unique<plugins::PluginProxy>(hostBin, "VST3", bundle);
        if (!p->launch(sr, 2048))
        {
            std::printf("FAIL: instance %d would not launch\n", i);
            return 1;
        }
        proxies.push_back(std::move(p));
        if ((i + 1) % 10 == 0) std::printf("  launched %d/%d\n", i + 1, instances);
    }

    // 50 tracks, one clip + one slot each
    SampleCache cache;
    auto tone = std::make_shared<juce::AudioBuffer<float>>(1, (int) sr * 4);
    for (int i = 0; i < tone->getNumSamples(); ++i)
        tone->setSample(0, i, 0.05f * std::sin(2.0 * juce::MathConstants<double>::pi * 220.0 * i / sr));
    cache.put("tone", std::move(tone));

    SnapshotExchange exchange;
    Engine eng(exchange);
    Compiler compiler(cache, exchange);
    compiler.resolveProcessor = [&](const std::string& id) -> RtProcessor* {
        return proxies[(size_t) atoi(id.c_str())].get();
    };
    compiler.resolveLatency = [](const std::string&) { return 0; };

    ProjectModel m;
    m.sampleRate = sr;
    for (int i = 0; i < instances; ++i)
    {
        TrackModel t; t.id = "t" + std::to_string(i); t.ord = i;
        ClipModel c; c.id = "c" + std::to_string(i); c.assetRef = "tone";
        c.start = 0; c.length = (int64_t) sr * 4;
        t.clips.push_back(c);
        PluginSlotModel s; s.id = std::to_string(i); s.ord = 1;
        t.chain.push_back(s);
        m.tracks.push_back(t);
    }
    compiler.compileAndPublish(m);

    // param edit storm on the message thread while rendering
    std::atomic<bool> stop { false };
    std::thread storm([&] {
        uint32_t s = 12345;
        while (!stop.load())
        {
            s = s * 1103515245 + 12345;
            proxies[(s >> 8) % (uint32_t) instances]->setParam(0, ((s >> 16) % 1000) / 1000.0);
            std::this_thread::sleep_for(std::chrono::milliseconds(2)); // ~500 edits/s
        }
    });

    std::vector<float> l(blockSize), r(blockSize);
    float* out[2] = { l.data(), r.data() };
    eng.transport().playing = true;
    eng.transport().seek(0);
    for (int i = 0; i < 20; ++i) eng.render(out, 2, blockSize); // warm-up

    std::vector<double> times;
    times.reserve((size_t) blocks);
    for (int b = 0; b < blocks; ++b)
    {
        const auto t0 = std::chrono::steady_clock::now();
        eng.render(out, 2, blockSize);
        times.push_back(std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - t0).count());
        if (eng.transport().position.load() > (int64_t) sr * 3) eng.transport().seek(0);
    }
    stop.store(true);
    storm.join();

    uint64_t missed = 0;
    for (const auto& p : proxies) missed += p->missedBlocks();

    std::sort(times.begin(), times.end());
    const double p50 = times[times.size() / 2];
    const double p99 = times[(size_t) ((double) times.size() * 0.99)];
    const double worst = times.back();
    int over = 0;
    for (double t : times) if (t > budgetMs) ++over;

    std::printf("\nrender time: p50 %.2f ms  p99 %.2f ms  max %.2f ms  (budget %.2f ms)\n",
                p50, p99, worst, budgetMs);
    std::printf("blocks over budget: %d/%d   sandbox deadline misses: %llu\n",
                over, blocks, (unsigned long long) missed);
    std::printf("output level sane: %s\n", std::abs(l[0]) < 10.0f ? "yes" : "NO");

    const bool pass = over == 0 && missed == 0;
    std::printf("\n[%s] %d-instance session within callback budget, zero overruns under param storm\n",
                pass ? "PASS" : "FAIL", instances);
    for (auto& p : proxies) p->shutdown();
    return pass ? 0 : 1;
}
