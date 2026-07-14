// P4 chain integration tests: plugin slots in the CRDT sync across replicas,
// the compiler builds chains into snapshots, the RT engine renders through
// real sandboxed TestGain processes, and PDC aligns tracks with unequal
// chain latencies.
//
// Usage: plugin_chain_tests <plugin_host> <TestGain.vst3>

#include "../crdt/ProjectDoc.h"
#include "../plugins/PluginProxy.h"
#include "../engine/Compiler.h"
#include "../engine/Engine.h"
#include <juce_events/juce_events.h>
#include <cstdio>

using namespace daw;
using namespace daw::engine;

static int failures = 0;
static void check(bool cond, const char* label, const std::string& detail = {})
{
    if (!cond) ++failures;
    std::printf("  [%s] %s%s%s\n", cond ? "PASS" : "FAIL", label,
                detail.empty() ? "" : " — ", detail.c_str());
}
static void section(const char* t) { std::printf("\n=== %s ===\n", t); }

int main(int argc, char** argv)
{
    if (argc < 3) { std::printf("usage: plugin_chain_tests <plugin_host> <TestGain.vst3>\n"); return 2; }
    juce::ScopedJuceInitialiser_GUI init;
    const juce::File hostBin { juce::String(argv[1]) };
    const juce::String bundle { argv[2] };
    std::printf("P4 plugin chain tests\n");

    // ---- 1. slots + params sync across CRDT replicas -------------------------
    section("1. Plugin slots + per-param CRDT sync");
    {
        crdt::ProjectDoc a("alice"), b("bob");
        a.initProjectIfEmpty();
        a.addTrack("t1", "Guitar", 1);
        a.addPluginSlot("t1", "s1", "TestGain", "DAW Tests", 1.0);
        a.setPluginParam("t1", "s1", 0, 0.375); // -6 dB
        b.doc().applyUpdate(a.doc().diffSince(b.doc().stateVector()));

        auto modelB = b.toModel();
        check(modelB.tracks.size() == 1 && modelB.tracks[0].chain.size() == 1,
              "slot synced to peer replica");
        const auto& slot = modelB.tracks[0].chain[0];
        check(slot.name == "TestGain" && slot.params.count(0) > 0
                  && std::abs(slot.params.at(0) - 0.375) < 1e-9,
              "param value synced per-param (CRDT LWW register)");

        // concurrent different-param edits merge (no locks needed, §4.6)
        a.setPluginParam("t1", "s1", 0, 0.5);
        b.setPluginParam("t1", "s1", 2, 1.0);
        a.doc().applyUpdate(b.doc().diffSince(a.doc().stateVector()));
        b.doc().applyUpdate(a.doc().diffSince(b.doc().stateVector()));
        check(a.canonicalJson() == b.canonicalJson(), "concurrent param edits converge");
        const auto mergedModel = a.toModel();
        const auto& mergedSlot = mergedModel.tracks[0].chain[0];
        check(mergedSlot.params.count(0) && mergedSlot.params.at(0) == 0.5
                  && mergedSlot.params.count(2) && mergedSlot.params.at(2) == 1.0,
              "both param edits present after merge");
    }

    // ---- 2. chain renders through a real sandboxed plugin --------------------
    section("2. Snapshot chain -> sandboxed plugin -> audible");
    plugins::PluginProxy gainPlugin(hostBin, "VST3", bundle);
    check(gainPlugin.launch(48000.0, 2048), "sandbox launched");
    gainPlugin.setParam(0, 0.375); // -6 dB
    juce::Thread::sleep(50);

    {
        SampleCache cache;
        auto buf = std::make_shared<juce::AudioBuffer<float>>(1, 48000);
        for (int i = 0; i < 48000; ++i) buf->setSample(0, i, 0.5f);
        cache.put("tone", std::move(buf));

        SnapshotExchange exchange;
        Engine eng(exchange);
        Compiler compiler(cache, exchange);
        compiler.resolveProcessor = [&](const std::string& id) -> RtProcessor* {
            return id == "s1" ? &gainPlugin : nullptr;
        };
        compiler.resolveLatency = [&](const std::string&) { return 0; };

        ProjectModel m;
        TrackModel t; t.id = "t1"; t.ord = 1;
        ClipModel c; c.id = "c1"; c.assetRef = "tone"; c.start = 0; c.length = 48000;
        t.clips.push_back(c);
        PluginSlotModel s; s.id = "s1"; s.ord = 1; s.name = "TestGain";
        t.chain.push_back(s);
        m.tracks.push_back(t);
        compiler.compileAndPublish(m);

        std::vector<float> l(512), r(512);
        float* out[2] = { l.data(), r.data() };
        eng.transport().playing = true;
        eng.transport().seek(0);
        eng.render(out, 2, 512); // warm the bridge
        eng.render(out, 2, 512);
        const float expected = 0.5f * std::pow(10.0f, -6.0f / 20.0f);
        check(std::abs(l[0] - expected) < 1e-3f,
              "clip renders through the sandboxed chain at -6 dB",
              "L=" + std::to_string(l[0]));
        check(gainPlugin.missedBlocks() == 0, "sandbox met every RT deadline");

        // unknown slot (plugin not installed locally) renders as bypass
        m.tracks[0].chain[0].id = "s-unknown";
        compiler.compileAndPublish(m);
        eng.transport().seek(0);
        eng.render(out, 2, 512);
        check(std::abs(l[0] - 0.5f) < 1e-5f, "missing plugin = clean bypass (stem-less fallback)");
        exchange.rtStopped();
    }

    // ---- 3. PDC: unequal chain latencies align at the master -----------------
    section("3. PDC: latent chain vs dry track align");
    plugins::PluginProxy latentPlugin(hostBin, "VST3", bundle);
    check(latentPlugin.launch(48000.0, 2048), "latent sandbox launched");
    // find Latency param index by name, set 512 samples
    int latIndex = -1;
    if (auto* arr = latentPlugin.paramsInfo().getArray())
        for (const auto& p : *arr)
            if (p.getProperty("name", "").toString() == "Latency")
                latIndex = (int) p.getProperty("index", -1);
    latentPlugin.setParam(latIndex, 512.0 / 4096.0);
    juce::Thread::sleep(50);
    {   // pump a few blocks so the latency change reaches the report
        std::vector<float> z(512, 0.0f);
        float* zs[2] = { z.data(), z.data() };
        for (int i = 0; i < 4; ++i) latentPlugin.process(zs, 2, 512);
        juce::Thread::sleep(30);
    }
    check(latentPlugin.latencySamples() == 512, "plugin reports 512-sample latency",
          std::to_string(latentPlugin.latencySamples()));

    {
        SampleCache cache;
        auto impulse = std::make_shared<juce::AudioBuffer<float>>(1, 4096);
        impulse->clear();
        impulse->setSample(0, 1000, 1.0f); // single impulse at source sample 1000
        cache.put("impulse", std::move(impulse));

        SnapshotExchange exchange;
        Engine eng(exchange);
        Compiler compiler(cache, exchange);
        compiler.resolveProcessor = [&](const std::string& id) -> RtProcessor* {
            return id == "latent" ? &latentPlugin : nullptr;
        };
        compiler.resolveLatency = [&](const std::string& id) {
            return id == "latent" ? latentPlugin.latencySamples() : 0;
        };

        ProjectModel m;
        TrackModel a; a.id = "a"; a.ord = 1; a.pan = -1.0f; // latent chain -> L
        ClipModel ca; ca.id = "ca"; ca.assetRef = "impulse"; ca.start = 0; ca.length = 4096;
        a.clips.push_back(ca);
        PluginSlotModel sl; sl.id = "latent"; sl.ord = 1;
        a.chain.push_back(sl);
        TrackModel b = a; b.id = "b"; b.ord = 2; b.pan = 1.0f; // dry -> R
        b.chain.clear();
        b.clips[0].id = "cb";
        m.tracks.push_back(a);
        m.tracks.push_back(b);
        compiler.compileAndPublish(m);

        // render 4096 samples contiguously and find each channel's impulse
        std::vector<float> L, R;
        std::vector<float> l(512), r(512);
        float* out[2] = { l.data(), r.data() };
        eng.transport().playing = true;
        eng.transport().seek(0);
        for (int blk = 0; blk < 8; ++blk)
        {
            eng.render(out, 2, 512);
            L.insert(L.end(), l.begin(), l.end());
            R.insert(R.end(), r.begin(), r.end());
        }
        const auto peakIndex = [](const std::vector<float>& v) {
            int best = 0;
            for (int i = 1; i < (int) v.size(); ++i)
                if (std::abs(v[(size_t) i]) > std::abs(v[(size_t) best])) best = i;
            return best;
        };
        const int li = peakIndex(L), ri = peakIndex(R);
        check(li == 1000 + 512, "latent track's impulse lands at 1000 + plugin latency",
              "L=" + std::to_string(li));
        check(ri == li, "PDC delays the dry track to sample-exact alignment",
              "R=" + std::to_string(ri) + " vs L=" + std::to_string(li));
        exchange.rtStopped();
    }

    gainPlugin.shutdown();
    latentPlugin.shutdown();
    std::printf("\n%s\n", failures == 0 ? "ALL CHECKS PASSED" : "SOME CHECKS FAILED");
    return failures == 0 ? 0 : 1;
}
