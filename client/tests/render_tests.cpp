// P5 render-path tests (freeze · auto-stems · export), on the P5a engine:
//   1. manual freeze: substituted playback == live plugin playback,
//      with the sandboxes gone (CPU relief is real)
//   2. auto-stem: owner's StemService publishes; a peer WITHOUT the plugin
//      hears the owner's tone from doc + asset store alone (owner offline)
//   3. owner tweaks a knob -> stem re-renders + version bumps, no user action
//   4. export: wav 16/24/32f + m4a bounce; per-track stems; bounce of the
//      same doc state on two replicas holding the same assets is
//      byte-identical
//
// Usage: render_tests <plugin_host> <TestGain.vst3> <assetPort>
// (orchestrated by client/tests/run_render_tests.sh)

#include "../render/StemService.h"
#include "../render/Export.h"
#include "../crdt/ProjectDoc.h"
#include <juce_events/juce_events.h>
#include <cstdio>
#include <thread>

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

static AudioSource makeTone(double freq, int samples)
{
    auto b = std::make_shared<juce::AudioBuffer<float>>(2, samples);
    for (int ch = 0; ch < 2; ++ch)
        for (int i = 0; i < samples; ++i)
            b->setSample(ch, i, 0.25f * (float) std::sin(
                2.0 * juce::MathConstants<double>::pi * freq * i / 48000.0));
    return b;
}

/** Render [0,len) of a model through a fresh pipeline. */
static juce::AudioBuffer<float> renderModel(
    const ProjectModel& m, SampleCache& cache, int64_t len,
    std::function<RtProcessor*(const std::string&)> proc = {},
    std::function<int(const std::string&)> lat = {})
{
    OfflineRenderer r(cache);
    r.resolveProcessor = std::move(proc);
    r.resolveLatency = std::move(lat);
    juce::AudioBuffer<float> out;
    r.renderToBuffer(m, 0, len, out);
    return out;
}

static float maxDiff(const juce::AudioBuffer<float>& a, const juce::AudioBuffer<float>& b)
{
    float d = 0;
    for (int ch = 0; ch < 2; ++ch)
        for (int i = 0; i < std::min(a.getNumSamples(), b.getNumSamples()); ++i)
            d = std::max(d, std::abs(a.getSample(ch, i) - b.getSample(ch, i)));
    return d;
}

static juce::String fileHash(const juce::File& f)
{
    juce::FileInputStream in(f);
    return juce::SHA256(in).toHexString();
}

int main(int argc, char** argv)
{
    juce::ScopedJuceInitialiser_GUI init;
    if (argc < 4) { std::printf("usage: render_tests <plugin_host> <TestGain.vst3> <assetPort>\n"); return 1; }
    const juce::File hostBin { juce::String(argv[1]) };
    const std::string bundle = argv[2];
    const juce::String assetBase = "http://127.0.0.1:" + juce::String(atoi(argv[3]));
    std::printf("P5 render-path tests (assets at %s)\n", assetBase.toRawUTF8());

    const juce::File work = juce::File::getSpecialLocation(juce::File::tempDirectory)
                                .getChildFile("daw-render-tests");
    work.deleteRecursively();
    work.createDirectory();

    // ---- 1. manual freeze --------------------------------------------------
    section("1. Manual freeze: stem == live, sandboxes gone");
    SampleCache cacheA;
    cacheA.put("tone", makeTone(220.0, 48000));

    ProjectModel m;
    m.sampleRate = 48000.0;
    TrackModel t; t.id = "t1"; t.ord = 1;
    ClipModel c; c.id = "c1"; c.assetRef = "tone"; c.start = 4000; c.length = 40000;
    t.clips.push_back(c);
    PluginSlotModel slot; slot.id = "fx1"; slot.ord = 1; slot.bundlePath = bundle;
    slot.params[0] = 0.375; // -6 dB on TestGain's mapping
    t.chain.push_back(slot);
    m.tracks.push_back(t);
    const int64_t len = 48000 + 4000;

    // live render through a dedicated sandbox
    juce::AudioBuffer<float> live;
    {
        plugins::PluginProxy p(hostBin, "VST3", juce::String(bundle));
        check(p.launch(48000.0, 2048), "live sandbox launched");
        p.setParam(0, 0.375);
        std::vector<float> z(512, 0.0f);
        float* zs[2] = { z.data(), z.data() };
        for (int i = 0; i < 4; ++i) p.process(zs, 2, 512);
        live = renderModel(m, cacheA, len,
                           [&](const std::string&) { return &p; },
                           [&](const std::string&) { return p.latencySamples(); });
        p.shutdown();
    }

    // freeze: render stem, land it in the cache, substitute — NO sandbox
    const auto stem = render::renderTrackStem(m, "t1", cacheA, hostBin);
    check(stem.ok, "stem rendered", stem.error.toStdString());
    cacheA.load("stemref-manual", stem.wavFile);
    m.tracks[0].freeze = { "stemref-manual", stem.stemStart, stem.stemLength, 1.0, 1, true };
    const auto frozen = renderModel(m, cacheA, len); // no resolvers at all
    const float d1 = maxDiff(live, frozen);
    check(d1 < 1e-6f, "frozen playback bit-close to live plugin playback",
          "maxDiff=" + std::to_string(d1));

    // ---- 2 + 3. auto-stem via StemService, peer without the plugin ---------
    section("2. Auto-stem: owner publishes, plugin-less peer hears the tone");
    net::TransferManager tmA(assetBase, work.getChildFile("cacheA"));
    net::TransferManager tmB(assetBase, work.getChildFile("cacheB"));

    crdt::ProjectDoc docA("owner");
    docA.initProjectIfEmpty();
    docA.addTrack("t1", "Guitar", 1);
    docA.addClip("t1", "c1", "tone", 4000, 40000);
    docA.addPluginSlot("t1", "fx1", "TestGain", "DAW", 1.0);
    docA.setPluginParam("t1", "fx1", 0, 0.375);

    render::StemService serviceA(docA, cacheA, tmA, hostBin, /*debounceMs*/ 200);
    std::atomic<bool> published { false };
    serviceA.onStemPublished = [&] { published.store(true); };

    // owner's model needs the local bundle path (per-machine install info)
    const auto ownerModel = [&] {
        auto mm = docA.toModel();
        for (auto& tt : mm.tracks)
            for (auto& ss : tt.chain) ss.bundlePath = bundle;
        return mm;
    };
    const auto deadline = juce::Time::getMillisecondCounter() + 30000;
    while (!published.load() && juce::Time::getMillisecondCounter() < deadline)
    {
        serviceA.poll(ownerModel());
        juce::Thread::sleep(50);
    }
    check(published.load(), "StemService rendered + uploaded + wrote CRDT (auto)");
    auto modelA = docA.toModel();
    const std::string stemRef1 = modelA.tracks[0].freeze.stemRef;
    check(!stemRef1.empty() && stemRef1.rfind("sha256:", 0) == 0,
          "freeze.stemRef is a content address", stemRef1);

    // "owner offline": peer gets only the doc bytes + the asset store
    crdt::ProjectDoc docB("peer");
    docB.doc().applyUpdate(docA.doc().diffSince(docB.doc().stateVector()));
    auto modelB = docB.toModel(); // no bundlePath on B: plugin unavailable
    SampleCache cacheB;           // no "tone"? peer needs source only if live;
    cacheB.put("tone", makeTone(220.0, 48000)); // (clip asset synced via C3 normally)
    const juce::File stemFileB = tmB.download(juce::String(stemRef1));
    check(stemFileB.existsAsFile(), "peer downloaded the stem from the asset store");
    cacheB.load(stemRef1, stemFileB);

    const auto peerOut = renderModel(modelB, cacheB, len); // resolvers: none
    const float d2 = maxDiff(live, peerOut);
    check(d2 < 1e-6f, "plugin-less peer hears the owner's tone (owner offline)",
          "maxDiff=" + std::to_string(d2));

    section("3. Owner tweaks a knob -> stem updates automatically");
    docA.setPluginParam("t1", "fx1", 0, 0.25); // -12 dB
    published.store(false);
    const auto deadline2 = juce::Time::getMillisecondCounter() + 30000;
    while (!published.load() && juce::Time::getMillisecondCounter() < deadline2)
    {
        serviceA.poll(ownerModel());
        juce::Thread::sleep(50);
    }
    check(published.load(), "knob tweak triggered a debounced re-render");
    modelA = docA.toModel();
    const std::string stemRef2 = modelA.tracks[0].freeze.stemRef;
    check(stemRef2 != stemRef1 && modelA.tracks[0].freeze.version == 2,
          "new stem content + version bump");

    docB.doc().applyUpdate(docA.doc().diffSince(docB.doc().stateVector()));
    modelB = docB.toModel();
    cacheB.load(stemRef2, tmB.download(juce::String(stemRef2)));
    const auto peerOut2 = renderModel(modelB, cacheB, len);
    float peak1 = 0, peak2 = 0;
    for (int i = 0; i < (int) len; ++i)
    {
        peak1 = std::max(peak1, std::abs(peerOut.getSample(0, i)));
        peak2 = std::max(peak2, std::abs(peerOut2.getSample(0, i)));
    }
    check(std::abs(peak2 / peak1 - 0.5f) < 0.01f,
          "peer's tone followed the knob (-6 -> -12 dB halves amplitude)",
          "ratio=" + std::to_string(peak2 / peak1));

    // ---- 4. export -----------------------------------------------------------
    section("4. Export: wav depths, m4a, stems, cross-replica identical bounce");
    OfflineRenderer rendA(cacheB); // use peer replica's view for the bounce
    for (auto fmt : { render::ExportFormat::Wav16, render::ExportFormat::Wav24,
                      render::ExportFormat::Wav32f })
    {
        const auto r = render::exportMaster(rendA, modelB,
            work.getChildFile("bounce-" + juce::String((int) fmt) + ".wav"), fmt, 4800);
        check(r.ok && r.file.getSize() > 100000,
              ("wav bounce depth-variant " + juce::String((int) fmt)).toRawUTF8());
    }
    const auto m4a = render::exportMaster(rendA, modelB, work.getChildFile("bounce.m4a"),
                                          render::ExportFormat::M4a, 4800);
    check(m4a.ok && m4a.file.getSize() > 10000, "m4a bounce via afconvert",
          m4a.error.toStdString());

    const auto stems = render::exportStems(rendA, modelB, work.getChildFile("stems"), 4800);
    check(stems.size() == 1 && stems[0].ok && stems[0].file.existsAsFile(),
          "per-track stem export");

    // same doc state on two "machines" holding the same assets -> identical
    OfflineRenderer rendA2(cacheA);
    // give replica A the same substituted view (it also has the stem cached)
    auto modelA2 = docA.toModel(); // no bundlePath -> substitution kicks in on A too
    cacheA.load(stemRef2, tmA.download(juce::String(stemRef2)));
    const auto b1 = render::exportMaster(rendA2, modelA2, work.getChildFile("m1.wav"),
                                         render::ExportFormat::Wav24, 4800);
    const auto b2 = render::exportMaster(rendA, modelB, work.getChildFile("m2.wav"),
                                         render::ExportFormat::Wav24, 4800);
    check(b1.ok && b2.ok && fileHash(b1.file) == fileHash(b2.file),
          "bounce of the same doc state byte-identical across replicas",
          b1.ok && b2.ok ? "sha256 match" : "render failed");

    std::printf("\n%s\n", failures == 0 ? "ALL CHECKS PASSED" : "SOME CHECKS FAILED");
    return failures == 0 ? 0 : 1;
}
