// P1 state-layer tests: yrs FFI round-trip, C++<->C++ replica convergence,
// C++<->JS (real Yjs) binary interop via server/test/interop.mjs, and the
// full chain CRDT doc -> ProjectModel -> C1 snapshot -> rendered audio.
//
// Run from the repo root: build/crdt_tests_artefacts/crdt_tests <scratch-dir>

#include "../crdt/ProjectDoc.h"
#include "../engine/Compiler.h"
#include "../engine/Engine.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>

using namespace daw::crdt;
using namespace daw::engine;

static int failures = 0;
static void check(bool cond, const char* label, const std::string& detail = {})
{
    if (!cond) ++failures;
    std::printf("  [%s] %s%s%s\n", cond ? "PASS" : "FAIL", label,
                detail.empty() ? "" : " — ", detail.c_str());
}
static void section(const char* t) { std::printf("\n=== %s ===\n", t); }

static void writeFile(const juce::File& f, const Bytes& b)
{
    f.deleteFile();
    juce::FileOutputStream os(f);
    os.write(b.data(), b.size());
}
static Bytes readFile(const juce::File& f)
{
    juce::MemoryBlock mb;
    f.loadFileAsData(mb);
    const auto* p = (const uint8_t*) mb.getData();
    return Bytes(p, p + mb.getSize());
}

static void makeFixture(ProjectDoc& d)
{
    d.initProjectIfEmpty();
    d.addTrack("t1", "Guitar", 1);
    d.addTrack("t2", "Bass", 2);
    d.addClip("t1", "c1", "asset-guitar-di", 48000, 96000);
    d.addClip("t1", "c2", "", 200000, 48000); // no asset yet (placeholder)
    d.addClip("t2", "c3", "asset-bass-di", 0, 48000);
}

static void testCppReplicaConvergence()
{
    section("1. C++ <-> C++ replica sync via state-vector diffs");
    ProjectDoc a("alice");
    makeFixture(a);
    ProjectDoc b("bob");

    // catch-up: b sends its SV, a answers with a diff (the C2 hello flow)
    b.doc().applyUpdate(a.doc().diffSince(b.doc().stateVector()));
    check(a.canonicalJson() == b.canonicalJson(), "late joiner catches up to identical state");

    // concurrent edits, then exchange
    a.setClipField("t1", "c1", "start", (int64_t) 12000); // alice moves c1
    b.setMixer("t2", -6.0, -0.25);                        // bob mixes t2
    const Bytes fromA = a.doc().diffSince(b.doc().stateVector());
    const Bytes fromB = b.doc().diffSince(a.doc().stateVector());
    a.doc().applyUpdate(fromB);
    b.doc().applyUpdate(fromA);
    check(a.canonicalJson() == b.canonicalJson(), "concurrent edits converge");
    check(a.toModel().tracks.size() == 2 && a.canonicalJson().find("12000") != std::string::npos,
          "both edits present after merge");

    // LWW conflict: same field, both sides, concurrently
    a.setClipField("t1", "c1", "gain", -3.0);
    b.setClipField("t1", "c1", "gain", -9.0);
    b.doc().applyUpdate(a.doc().diffSince(b.doc().stateVector()));
    a.doc().applyUpdate(b.doc().diffSince(a.doc().stateVector()));
    check(a.canonicalJson() == b.canonicalJson(), "LWW field conflict converges to one winner");
}

static void testJsInterop(const juce::File& scratch, const juce::File& repoRoot)
{
    section("2. C++ (yrs) <-> JS (Yjs) binary interop");
    ProjectDoc cpp("cpp-peer");
    makeFixture(cpp);

    writeFile(scratch.getChildFile("cpp-update.bin"), cpp.doc().diffSince({}));

    const juce::String cmd = "cd \"" + repoRoot.getFullPathName() + "/server\" && node test/interop.mjs \""
                             + scratch.getFullPathName() + "\"";
    const int rc = std::system(cmd.toRawUTF8());

    // relay the JS-side field verifications into this test's output
    const auto report = juce::JSON::parse(scratch.getChildFile("js-report.json").loadFileAsString());
    int jsChecks = 0;
    if (auto* arr = report.getProperty("checks", juce::var()).getArray())
        for (const auto& c : *arr)
        {
            ++jsChecks;
            check((bool) c.getProperty("pass", false),
                  ("JS: " + c.getProperty("label", "?").toString()).toRawUTF8(),
                  c.getProperty("detail", "").toString().toStdString());
        }
    check(rc == 0 && jsChecks > 0, "interop.mjs ran and applied the C++ update",
          "exit=" + std::to_string(rc));

    // apply JS edits back into the C++ replica
    const uint8_t err = cpp.doc().applyUpdate(readFile(scratch.getChildFile("js-update.bin")));
    check(err == 0, "JS-authored update applies cleanly to yrs doc", "err=" + std::to_string(err));

    // convergence: C++'s merged full state must be a no-op when applied back
    // to the JS replica (a plain "diff is empty" test doesn't work — Yjs
    // diffs always carry the delete-set, even when the peer already has it)
    writeFile(scratch.getChildFile("cpp-final.bin"), cpp.doc().diffSince({}));
    const int rc2 = std::system((cmd + " verify").toRawUTF8());
    check(rc2 == 0, "JS confirms convergence with C++ post-merge state", "exit=" + std::to_string(rc2));

    // semantic checks on the merged doc
    auto model = cpp.toModel();
    check(model.tracks.size() == 3, "JS-added track visible in C++ model",
          "tracks=" + std::to_string(model.tracks.size()));
    const TrackModel* t1 = nullptr;
    const TrackModel* t3 = nullptr;
    for (const auto& t : model.tracks)
    {
        if (t.id == "t1") t1 = &t;
        if (t.id == "t3") t3 = &t;
    }
    check(t1 != nullptr && t1->clips.size() == 1, "JS clip removal visible in C++",
          t1 ? "clips=" + std::to_string(t1->clips.size()) : "t1 missing");
    check(t1 != nullptr && !t1->clips.empty() && t1->clips[0].start == 24000,
          "JS move gesture (start=24000) visible in C++",
          t1 && !t1->clips.empty() ? std::to_string(t1->clips[0].start) : "-");
    check(t3 != nullptr && std::abs(t3->pan - 0.5f) < 1e-6f && std::abs(t3->gainDb + 3.0f) < 1e-6f,
          "JS track mixer values visible in C++");
}

static void testDocToAudio()
{
    section("3. Full chain: CRDT doc -> model -> snapshot -> rendered audio");
    ProjectDoc doc("solo");
    makeFixture(doc);

    SampleCache cache;
    auto buf = std::make_shared<juce::AudioBuffer<float>>(1, 48000);
    for (int i = 0; i < 48000; ++i) buf->setSample(0, i, 0.5f);
    cache.put("asset-bass-di", std::move(buf));

    SnapshotExchange exchange;
    Engine engine(exchange);
    Compiler compiler(cache, exchange);
    compiler.compileAndPublish(doc.toModel());

    std::vector<float> l(256, -1.0f), r(256, -1.0f);
    float* out[2] = { l.data(), r.data() };
    engine.transport().playing = true;
    engine.transport().seek(0);
    engine.render(out, 2, 256);
    // c3 (t2, start 0, center pan, unity): 0.5 on both channels;
    // c1/c2 don't intersect [0,256) and c2's asset is a placeholder anyway
    check(std::abs(l[0] - 0.5f) < 1e-5f && std::abs(r[0] - 0.5f) < 1e-5f,
          "CRDT-defined clip renders through the C1 snapshot path",
          "L=" + std::to_string(l[0]));

    // a CRDT move gesture is audible after recompile
    doc.setClipField("t2", "c3", "start", (int64_t) 1000000);
    compiler.compileAndPublish(doc.toModel());
    engine.transport().seek(0);
    engine.render(out, 2, 256);
    check(l[0] == 0.0f, "CRDT move gesture reflected in rendered audio");
    exchange.rtStopped();
}

int main(int argc, char** argv)
{
    std::printf("P1 CRDT state-layer tests (yrs %s)\n", "v0.26.0");
    const juce::File scratch = argc > 1
        ? juce::File(juce::String(argv[1]))
        : juce::File::getSpecialLocation(juce::File::tempDirectory).getChildFile("daw-crdt-tests");
    scratch.createDirectory();
    // repo root = this binary lives in client/build/..., walk up to find server/
    juce::File root = juce::File::getSpecialLocation(juce::File::currentExecutableFile);
    while (root.getParentDirectory() != root && !root.getChildFile("server").isDirectory())
        root = root.getParentDirectory();

    testCppReplicaConvergence();
    testJsInterop(scratch, root);
    testDocToAudio();

    std::printf("\n%s\n", failures == 0 ? "ALL CHECKS PASSED" : "SOME CHECKS FAILED");
    return failures == 0 ? 0 : 1;
}
