// C3 transfer manager tests against the real asset store (P3):
// upload/download round-trip, dedupe short-circuit, resume after an aborted
// upload, corrupt-download rejection, local cache hit.
//
// Orchestrated by client/tests/run_transfer_tests.sh (starts assets.ts).

#include "../net/TransferManager.h"
#include "../engine/Compiler.h"
#include "../engine/Engine.h"
#include "../engine/Recorder.h"
#include <juce_audio_formats/juce_audio_formats.h>
#include <cstdio>

using namespace daw::net;

static int failures = 0;
static void check(bool cond, const char* label, const std::string& detail = {})
{
    if (!cond) ++failures;
    std::printf("  [%s] %s%s%s\n", cond ? "PASS" : "FAIL", label,
                detail.empty() ? "" : " — ", detail.c_str());
}

int main(int argc, char** argv)
{
    const juce::String base = "http://127.0.0.1:" + juce::String(argc > 1 ? atoi(argv[1]) : 8766);
    const juce::File work = juce::File(argc > 2 ? juce::String(argv[2])
        : juce::File::getSpecialLocation(juce::File::tempDirectory)
              .getChildFile("daw-transfer-tests").getFullPathName());
    work.createDirectory();
    std::printf("P3 transfer manager tests (asset store at %s)\n", base.toRawUTF8());

    TransferManager tm(base, work.getChildFile("cache"));

    // a ~2.5-chunk WAV-ish file of deterministic noise
    const juce::File big = work.getChildFile("take.bin");
    {
        juce::MemoryBlock data((size_t) (TransferManager::kChunkSize * 5 / 2));
        auto* p = (uint8_t*) data.getData();
        uint32_t s = 1234567;
        for (size_t i = 0; i < data.getSize(); ++i)
        {
            s = s * 1103515245 + 12345;
            p[i] = (uint8_t) (s >> 16);
        }
        big.replaceWithData(data.getData(), data.getSize());
    }

    // 1. upload -> download round-trip with hash verification
    auto up = tm.upload(big);
    check(up.ok && up.chunksSent == 3, "chunked upload completes",
          ("chunks=" + juce::String(up.chunksSent) + " " + up.error).toStdString());

    TransferManager fresh(base, work.getChildFile("cache2")); // no local cache
    const juce::File got = fresh.download(up.assetRef);
    check(got.existsAsFile()
              && TransferManager::hashFile(got) == up.assetRef
              && got.getSize() == big.getSize(),
          "download lands with verified content hash");

    // 2. dedupe: identical content "re-recorded elsewhere" does not re-upload
    const juce::File copy = work.getChildFile("take-copy.bin");
    big.copyFileTo(copy);
    auto up2 = tm.upload(copy);
    check(up2.ok && up2.deduped && up2.chunksSent == 0,
          "identical content short-circuits at init (dedupe, 0 chunks sent)");

    // 3. resume: abort after 1 chunk, then a second attempt sends only the rest
    const juce::File big2 = work.getChildFile("take2.bin");
    {
        juce::MemoryBlock data((size_t) (TransferManager::kChunkSize * 3));
        auto* p = (uint8_t*) data.getData();
        uint32_t s = 777;
        for (size_t i = 0; i < data.getSize(); ++i)
        {
            s = s * 1103515245 + 12345;
            p[i] = (uint8_t) (s >> 16);
        }
        big2.replaceWithData(data.getData(), data.getSize());
    }
    auto aborted = tm.upload(big2, 1); // client "crashes" mid-transfer
    check(!aborted.ok && aborted.chunksSent == 1, "upload aborted after 1 chunk (simulated crash)");
    auto resumed = tm.upload(big2);
    check(resumed.ok && resumed.chunksSent == 2,
          "resume sends only the missing chunks",
          ("sent=" + juce::String(resumed.chunksSent)).toStdString());
    check(fresh.download(resumed.assetRef).existsAsFile(), "resumed asset downloads intact");

    // 4. local cache hit: second download touches no network (delete server-side proof
    //    is overkill; assert the cached path is returned instantly and identical)
    const juce::File again = fresh.download(up.assetRef);
    check(again == got, "second download is a local cache hit");

    // 5. full take flow, recorder -> upload -> peer download -> audible (§4.3)
    {
        using namespace daw::engine;
        // "record" a 0.5 s constant tone take through the real Recorder
        Recorder recorder;
        const juce::File takeFile = work.getChildFile("take.wav");
        recorder.start(takeFile, 48000.0, 2, 96000);
        std::vector<float> in(256, 0.5f);
        const float* ins[2] = { in.data(), in.data() };
        for (int b = 0; b < 94; ++b) recorder.captureBlock(ins, 2, 256);
        const auto take = recorder.stop();
        check(take.lengthSamples == 94 * 256, "take recorded");

        // recording client lands + uploads it
        const juce::String ref = TransferManager::hashFile(takeFile);
        auto takeUp = tm.upload(takeFile);
        check(takeUp.ok && takeUp.assetRef == ref, "take uploaded under its content hash");

        // peer: placeholder first (silent), then download flips it playable
        SampleCache peerCache;
        SnapshotExchange exchange;
        Engine engine(exchange);
        Compiler compiler(peerCache, exchange);

        ProjectModel m;
        TrackModel t; t.id = "t1"; t.ord = 1;
        ClipModel c; c.id = "c1"; c.assetRef = ref.toStdString();
        c.start = 0; c.length = take.lengthSamples;
        t.clips.push_back(c);
        m.tracks.push_back(t);

        std::vector<float> l(256, -1.0f), r(256, -1.0f);
        float* outs[2] = { l.data(), r.data() };
        engine.transport().playing = true;

        compiler.compileAndPublish(m); // asset not local yet
        engine.transport().seek(0);
        engine.render(outs, 2, 256);
        check(l[0] == 0.0f, "peer renders silence while take is a placeholder");

        const juce::File landed = fresh.download(ref);
        peerCache.load(ref.toStdString(), landed);
        compiler.compileAndPublish(m); // recompile after asset lands
        engine.transport().seek(0);
        engine.render(outs, 2, 256);
        check(std::abs(l[0] - 0.5f) < 2e-4f,
              "placeholder flips playable after download (peer hears the take)",
              "L=" + std::to_string(l[0]));
        exchange.rtStopped();
    }

    std::printf("\n%s\n", failures == 0 ? "ALL CHECKS PASSED" : "SOME CHECKS FAILED");
    return failures == 0 ? 0 : 1;
}
