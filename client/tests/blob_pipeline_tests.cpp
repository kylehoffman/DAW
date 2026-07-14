// P4 blob pipeline test (§5.2) — the full two-machine journey of opaque
// plugin state, headless:
//
//   client A: sandboxed plugin -> getState -> asset store (content-addressed)
//             -> CRDT stateBlob {assetRef, version} op
//   client B: op arrives -> download blob -> setState into ITS sandbox
//             -> getState again -> bytes must equal A's capture
//
// Run with TestGain always; pass a real plugin bundle (Archetype) as the
// 4th arg for the exit-criterion fidelity proof.
//
// Usage: blob_pipeline_tests <plugin_host> <TestGain.vst3> <assetPort> [realBundle]

#include "../crdt/ProjectDoc.h"
#include "../plugins/PluginProxy.h"
#include "../net/TransferManager.h"
#include <juce_events/juce_events.h>
#include <cstdio>

using namespace daw;
using namespace daw::plugins;

static int failures = 0;
static void check(bool cond, const char* label, const std::string& detail = {})
{
    if (!cond) ++failures;
    std::printf("  [%s] %s%s%s\n", cond ? "PASS" : "FAIL", label,
                detail.empty() ? "" : " — ", detail.c_str());
}

// A's capture -> asset store -> CRDT -> B restores; returns B's re-capture.
static void roundTrip(const juce::File& hostBin, const juce::String& bundle,
                      net::TransferManager& tmA, net::TransferManager& tmB,
                      const char* tag, const std::function<void(PluginProxy&)>& mutate)
{
    PluginProxy pluginA(hostBin, "VST3", bundle);
    check(pluginA.launch(48000.0, 2048), (std::string(tag) + ": A launches").c_str());
    mutate(pluginA);

    // debounce stand-in: capture at "gesture end"
    const juce::String stateA = pluginA.getStateB64();
    check(stateA.isNotEmpty(), (std::string(tag) + ": A captures state").c_str(),
          "b64=" + std::to_string(stateA.length()));

    // content-addressed upload (tiny blob: PUT /asset path)
    juce::MemoryOutputStream bytes;
    juce::Base64::convertFromBase64(bytes, stateA);
    const juce::File tmp = juce::File::getSpecialLocation(juce::File::tempDirectory)
                               .getChildFile("blob-" + juce::String(tag) + ".bin");
    tmp.replaceWithData(bytes.getData(), bytes.getDataSize());
    const auto up = tmA.upload(tmp);
    check(up.ok, (std::string(tag) + ": blob uploaded content-addressed").c_str());

    // CRDT: A repoints the slot's stateBlob; B's replica converges
    crdt::ProjectDoc docA("alice"), docB("bob");
    docA.initProjectIfEmpty();
    docA.addTrack("t1", "Guitar", 1);
    docA.addPluginSlot("t1", "s1", "Plugin", "Vendor", 1.0);
    docA.setPluginBlob("t1", "s1", up.assetRef.toStdString(), 1);
    docB.doc().applyUpdate(docA.doc().diffSince(docB.doc().stateVector()));
    const auto modelB = docB.toModel();
    check(modelB.tracks[0].chain[0].blobRef == up.assetRef.toStdString()
              && modelB.tracks[0].chain[0].blobVersion == 1,
          (std::string(tag) + ": blob ref + version synced via CRDT").c_str());

    // B: download by ref, restore into its own sandbox, re-capture
    const juce::File landed = tmB.download(juce::String(modelB.tracks[0].chain[0].blobRef));
    check(landed.existsAsFile(), (std::string(tag) + ": B downloaded the blob").c_str());
    juce::MemoryBlock blobBytes;
    landed.loadFileAsData(blobBytes);

    PluginProxy pluginB(hostBin, "VST3", bundle);
    check(pluginB.launch(48000.0, 2048), (std::string(tag) + ": B launches").c_str());
    check(pluginB.setStateB64(juce::Base64::toBase64(blobBytes.getData(), blobBytes.getSize())),
          (std::string(tag) + ": B restores the blob").c_str());
    const juce::String stateB = pluginB.getStateB64();

    // THE exit criterion: set on A, bit-identical after restore on B
    check(stateB == stateA,
          (std::string(tag) + ": state bit-identical across machines").c_str(),
          stateB == stateA ? "" : "A=" + std::to_string(stateA.length())
                                  + "b64 B=" + std::to_string(stateB.length()) + "b64");
    pluginA.shutdown();
    pluginB.shutdown();
}

int main(int argc, char** argv)
{
    if (argc < 4) { std::printf("usage: blob_pipeline_tests <plugin_host> <TestGain.vst3> <assetPort> [realBundle]\n"); return 2; }
    juce::ScopedJuceInitialiser_GUI init;
    const juce::File hostBin { juce::String(argv[1]) };
    const juce::String testGain { argv[2] };
    const juce::String base = "http://127.0.0.1:" + juce::String(atoi(argv[3]));
    std::printf("P4 blob pipeline tests (asset store at %s)\n", base.toRawUTF8());

    const juce::File work = juce::File::getSpecialLocation(juce::File::tempDirectory)
                                .getChildFile("daw-blob-tests");
    net::TransferManager tmA(base, work.getChildFile("cacheA"));
    net::TransferManager tmB(base, work.getChildFile("cacheB"));

    roundTrip(hostBin, testGain, tmA, tmB, "TestGain", [](PluginProxy& p) {
        p.setParam(0, 0.375); // -6 dB: state must carry it
        juce::Thread::sleep(60);
        std::vector<float> z(256, 0.0f);
        float* zs[2] = { z.data(), z.data() };
        for (int i = 0; i < 4; ++i) p.process(zs, 2, 256); // settle (P0-E lesson)
    });

    if (argc > 4)
    {
        std::printf("\n-- exit criterion: real plugin (%s) --\n",
                    juce::File(juce::String(argv[4])).getFileNameWithoutExtension().toRawUTF8());
        roundTrip(hostBin, juce::String(argv[4]), tmA, tmB, "Archetype", [](PluginProxy& p) {
            // nudge a couple of params so the blob differs from factory state
            p.setParam(3, 0.7);
            p.setParam(5, 0.3);
            juce::Thread::sleep(80);
            std::vector<float> z(256, 0.0f);
            float* zs[2] = { z.data(), z.data() };
            for (int i = 0; i < 8; ++i) p.process(zs, 2, 256);
            juce::Thread::sleep(50);
        });
    }

    std::printf("\n%s\n", failures == 0 ? "ALL CHECKS PASSED" : "SOME CHECKS FAILED");
    return failures == 0 ? 0 : 1;
}
