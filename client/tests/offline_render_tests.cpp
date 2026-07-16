// P5a offline render engine tests:
//   1. bit-identical to the live RT engine over the same range
//   2. deterministic (two renders byte-equal)
//   3. WAV output matches the buffer render
//   4. sandboxed latent plugin chain: impulse lands at the exact timeline
//      position at the right gain (PDC shift primed and trimmed)
//   5. faster than real time
//
// Usage: offline_render_tests <plugin_host> <TestGain.vst3>

#include "../engine/OfflineRenderer.h"
#include "../plugins/PluginProxy.h"
#include <juce_events/juce_events.h>
#include <cstdio>

using namespace daw::engine;

static int failures = 0;
static void check(bool cond, const char* label, const std::string& detail = {})
{
    if (!cond) ++failures;
    std::printf("  [%s] %s%s%s\n", cond ? "PASS" : "FAIL", label,
                detail.empty() ? "" : " — ", detail.c_str());
}

static ProjectModel makeArrangement()
{
    ProjectModel m;
    m.sampleRate = 48000.0;
    TrackModel t1; t1.id = "t1"; t1.ord = 1; t1.pan = -0.3f; t1.gainDb = -2.0f;
    ClipModel c1; c1.id = "c1"; c1.assetRef = "toneA"; c1.start = 1000; c1.length = 40000;
    c1.gainDb = -3.0f; c1.fadeInSamples = 500; c1.fadeOutSamples = 800;
    t1.clips.push_back(c1);
    TrackModel t2; t2.id = "t2"; t2.ord = 2; t2.pan = 0.6f;
    ClipModel c2; c2.id = "c2"; c2.assetRef = "toneB"; c2.start = 12000; c2.length = 30000;
    c2.offset = 100;
    t2.clips.push_back(c2);
    m.tracks.push_back(t1);
    m.tracks.push_back(t2);

    // U4: route t2 through a bus and send t1 to a return — the bit-identical
    // and determinism proofs below now cover the routing graph too
    m.tracks[1].output = "bus1";
    m.tracks[0].sends.push_back({ "ret1", -6.0f, false });
    TrackModel bus; bus.id = "bus1"; bus.ord = 5; bus.kind = TrackKind::Bus; bus.gainDb = -2.0f;
    TrackModel ret; ret.id = "ret1"; ret.ord = 6; ret.kind = TrackKind::Return; ret.pan = -0.4f;
    m.tracks.push_back(bus);
    m.tracks.push_back(ret);
    return m;
}

int main(int argc, char** argv)
{
    juce::ScopedJuceInitialiser_GUI init;
    std::printf("P5a offline render engine tests\n");

    SampleCache cache;
    for (const char* name : { "toneA", "toneB" })
    {
        auto b = std::make_shared<juce::AudioBuffer<float>>(2, 48000);
        const double f = name[4] == 'A' ? 220.0 : 330.0;
        for (int ch = 0; ch < 2; ++ch)
            for (int i = 0; i < 48000; ++i)
                b->setSample(ch, i, 0.3f * (float) std::sin(2.0 * juce::MathConstants<double>::pi
                                                            * f * i / 48000.0 + ch));
        cache.put(name, std::move(b));
    }
    const auto model = makeArrangement();
    const int64_t start = 500, length = 50000;

    // ---- 1. bit-identical to the live engine ---------------------------------
    juce::AudioBuffer<float> live(2, (int) length);
    {
        SnapshotExchange exchange;
        Engine engine(exchange);
        Compiler compiler(cache, exchange);
        compiler.compileAndPublish(model);
        engine.transport().playing = true;
        engine.transport().seek(start);
        std::vector<float> l(512), r(512);
        float* out[2] = { l.data(), r.data() };
        for (int64_t done = 0; done < length; done += 512)
        {
            engine.render(out, 2, 512);
            for (int i = 0; i < 512 && done + i < length; ++i)
            {
                live.setSample(0, (int) (done + i), l[(size_t) i]);
                live.setSample(1, (int) (done + i), r[(size_t) i]);
            }
        }
        exchange.rtStopped();
    }

    OfflineRenderer renderer(cache);
    juce::AudioBuffer<float> offline;
    auto res = renderer.renderToBuffer(model, start, length, offline);
    check(res.ok, "offline render completes");
    bool identical = offline.getNumSamples() == (int) length;
    for (int ch = 0; identical && ch < 2; ++ch)
        for (int i = 0; i < (int) length; ++i)
            if (offline.getSample(ch, i) != live.getSample(ch, i)) { identical = false; break; }
    check(identical, "offline output BIT-IDENTICAL to live RT render",
          identical ? "" : "diverged");

    // ---- 2. deterministic ------------------------------------------------------
    juce::AudioBuffer<float> second;
    renderer.renderToBuffer(model, start, length, second);
    bool deterministic = true;
    for (int ch = 0; deterministic && ch < 2; ++ch)
        for (int i = 0; i < (int) length; ++i)
            if (second.getSample(ch, i) != offline.getSample(ch, i)) { deterministic = false; break; }
    check(deterministic, "two renders byte-equal (deterministic)");

    // ---- 3. WAV output ---------------------------------------------------------
    const juce::File wavFile = juce::File::getSpecialLocation(juce::File::tempDirectory)
                                   .getChildFile("offline-render-test.wav");
    auto wavRes = renderer.renderToWav(model, start, length, wavFile, 24);
    check(wavRes.ok && wavFile.getSize() > (int64_t) length * 4,
          "WAV render lands on disk", ("bytes=" + juce::String(wavFile.getSize())).toStdString());
    {
        juce::AudioFormatManager fm;
        fm.registerBasicFormats();
        std::unique_ptr<juce::AudioFormatReader> reader(fm.createReaderFor(wavFile));
        check(reader != nullptr && (int64_t) reader->lengthInSamples == length
                  && reader->sampleRate == model.sampleRate,
              "WAV metadata correct");
        juce::AudioBuffer<float> read(2, (int) length);
        reader->read(&read, 0, (int) length, 0, true, true);
        float maxErr = 0;
        for (int i = 0; i < (int) length; ++i)
            maxErr = std::max(maxErr, std::abs(read.getSample(0, i) - offline.getSample(0, i)));
        check(maxErr < 2e-4f, "WAV content matches buffer render (24-bit tolerance)",
              "maxErr=" + std::to_string(maxErr));
    }

    // ---- 4. latent sandboxed chain: exact timeline alignment ------------------
    if (argc > 2)
    {
        const juce::File hostBin { juce::String(argv[1]) };
        const juce::String bundle { argv[2] };
        daw::plugins::PluginProxy plugin(hostBin, "VST3", bundle);
        check(plugin.launch(48000.0, 2048), "dedicated offline sandbox launched");
        // gain -6 dB + latency 512
        int latIndex = -1;
        if (auto* arr = plugin.paramsInfo().getArray())
            for (const auto& p : *arr)
                if (p.getProperty("name", "").toString() == "Latency")
                    latIndex = (int) p.getProperty("index", -1);
        plugin.setParam(0, 0.375);
        plugin.setParam(latIndex, 512.0 / 4096.0);
        juce::Thread::sleep(60);
        {   // pump so latency reaches the shm report
            std::vector<float> z(512, 0.0f);
            float* zs[2] = { z.data(), z.data() };
            for (int i = 0; i < 4; ++i) plugin.process(zs, 2, 512);
            juce::Thread::sleep(30);
        }
        check(plugin.latencySamples() == 512, "sandbox reports 512-sample latency");

        auto impulse = std::make_shared<juce::AudioBuffer<float>>(1, 8192);
        impulse->clear();
        impulse->setSample(0, 3000, 1.0f);
        cache.put("impulse", std::move(impulse));

        ProjectModel pm;
        pm.sampleRate = 48000.0;
        TrackModel t; t.id = "t"; t.ord = 1;
        ClipModel c; c.id = "c"; c.assetRef = "impulse"; c.start = 0; c.length = 8192;
        t.clips.push_back(c);
        PluginSlotModel s; s.id = "fx"; s.ord = 1;
        t.chain.push_back(s);
        pm.tracks.push_back(t);

        OfflineRenderer fxRenderer(cache);
        fxRenderer.resolveProcessor = [&](const std::string& id) -> RtProcessor* {
            return id == "fx" ? &plugin : nullptr;
        };
        fxRenderer.resolveLatency = [&](const std::string&) { return plugin.latencySamples(); };

        juce::AudioBuffer<float> fxOut;
        auto fxRes = fxRenderer.renderToBuffer(pm, 0, 8192, fxOut);
        check(fxRes.ok, "chain render completes");
        int peak = 0;
        for (int i = 1; i < fxOut.getNumSamples(); ++i)
            if (std::abs(fxOut.getSample(0, i)) > std::abs(fxOut.getSample(0, peak))) peak = i;
        check(peak == 3000, "impulse lands at its exact timeline sample (latency primed + trimmed)",
              "peak@" + std::to_string(peak));
        const float expected = std::pow(10.0f, -6.0f / 20.0f); // -6 dB, center pan unity
        check(std::abs(std::abs(fxOut.getSample(0, peak)) - expected) < 1e-3f,
              "plugin gain applied in offline render",
              "amp=" + std::to_string(fxOut.getSample(0, peak)));
        plugin.shutdown();
    }

    // ---- 4b. U5: MIDI through the real sandbox (SHM MIDI lane) -----------------
    if (argc > 3)
    {
        const juce::File hostBin { juce::String(argv[1]) };
        const juce::String synthBundle { argv[3] };
        daw::plugins::PluginProxy synth(hostBin, "VST3", synthBundle);
        check(synth.launch(48000.0, 2048), "TestSynth sandbox launched");

        ProjectModel pm;
        pm.sampleRate = 48000.0;
        TrackModel t; t.id = "inst"; t.ord = 1; t.kind = TrackKind::Instrument;
        ClipModel mc; mc.id = "mc"; mc.isMidi = true; mc.start = 0; mc.length = 48000;
        mc.notes.push_back({ "n1", 69, 4800, 24000, 127 }); // A440, max velocity
        t.clips.push_back(mc);
        PluginSlotModel slot; slot.id = "synth"; slot.ord = 1;
        t.chain.push_back(slot);
        pm.tracks.push_back(t);

        OfflineRenderer midiRenderer(cache);
        midiRenderer.resolveProcessor = [&](const std::string& id) -> RtProcessor* {
            return id == "synth" ? &synth : nullptr;
        };
        juce::AudioBuffer<float> out1, out2;
        auto r1 = midiRenderer.renderToBuffer(pm, 0, 48000, out1);
        check(r1.ok, "MIDI render completes");

        // silence before the note; sine during it (0.25 amp at vel 127)
        float preNote = 0, inNote = 0;
        for (int i = 0; i < 4700; ++i) preNote = std::max(preNote, std::abs(out1.getSample(0, i)));
        for (int i = 4800; i < 28000; ++i) inNote = std::max(inNote, std::abs(out1.getSample(0, i)));
        check(preNote == 0.0f, "silence before the note");
        check(std::abs(inNote - 0.25f) < 0.01f,
              "A440 sine through the SHM MIDI lane at the expected amplitude",
              "peak=" + std::to_string(inNote));
        float postNote = 0;
        for (int i = 29500; i < 48000; ++i) postNote = std::max(postNote, std::abs(out1.getSample(0, i)));
        check(postNote == 0.0f, "note-off silences (instant-release fixture)");

        // determinism through the sandbox (offline bit-repeatable incl. MIDI)
        auto r2 = midiRenderer.renderToBuffer(pm, 0, 48000, out2);
        bool identical = r2.ok;
        for (int i = 0; identical && i < 48000; ++i)
            identical = out1.getSample(0, i) == out2.getSample(0, i);
        check(identical, "MIDI sandbox render is byte-repeatable");
        synth.shutdown();
    }

    // ---- 5. faster than real time ---------------------------------------------
    std::printf("\n  render speed: %.1fx real time (%.0f ms wall for %.2f s of audio)\n",
                res.speedFactor, res.wallSeconds * 1000.0,
                (double) length / model.sampleRate);
    check(res.speedFactor > 5.0, "offline render is faster than real time",
          std::to_string((int) res.speedFactor) + "x");

    std::printf("\n%s\n", failures == 0 ? "ALL CHECKS PASSED" : "SOME CHECKS FAILED");
    return failures == 0 ? 0 : 1;
}
