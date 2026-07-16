// P1 state-layer tests: yrs FFI round-trip, C++<->C++ replica convergence,
// C++<->JS (real Yjs) binary interop via server/test/interop.mjs, and the
// full chain CRDT doc -> ProjectModel -> C1 snapshot -> rendered audio.
//
// Run from the repo root: build/crdt_tests_artefacts/crdt_tests <scratch-dir>

#include "../crdt/ProjectDoc.h"
#include "../crdt/UndoEngine.h"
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

static void testModelOrderStability()
{
    section("3b. toModel ordering is deterministic across reads (track-jump bug)");
    ProjectDoc d("order");
    d.initProjectIfEmpty();
    for (int i = 0; i < 6; ++i)
        d.addTrack("t" + std::to_string(i), "Track" + std::to_string(i), i + 1);
    for (int i = 0; i < 4; ++i)
        d.addClip("t0", "c" + std::to_string(i), "", i * 1000, 500);

    // yrs map iteration order varies per read; without the toModel sort the
    // UI reshuffles rows on every recompile
    const auto signature = [](const ProjectModel& m) {
        std::string s;
        for (const auto& t : m.tracks)
        {
            s += t.id + "(";
            for (const auto& c : t.clips) s += c.id + ",";
            s += ");";
        }
        return s;
    };
    const std::string first = signature(d.toModel());
    bool stable = true;
    for (int i = 0; i < 20 && stable; ++i)
        stable = signature(d.toModel()) == first;
    check(stable, "20 consecutive toModel() reads agree on track/clip order", first);
    check(first.rfind("t0(c0,c1,c2,c3,);t1", 0) == 0,
          "order is (ord,id) for tracks, (start,id) for clips", first);
}

static void testClipOps()
{
    section("4. Clip ops: split / join / slip / fades (P2)");
    ProjectDoc d("solo2");
    makeFixture(d); // t1: c1 (start 48000, len 96000, asset), c2

    // split c1 at its midpoint
    const auto splitRec = d.splitClip("t1", "c1", 96000);
    check(splitRec.added.size() == 2 && splitRec.removed.size() == 1,
          "split records inverse: 1 removed original, 2 added halves");
    const auto left = d.clipVar("t1", "c1");
    const std::string rightId = splitRec.added[1].clipId();
    const auto right = d.clipVar("t1", rightId);
    check((double) left.getProperty("length", 0.0) == 48000.0
          && (double) right.getProperty("start", 0.0) == 96000.0
          && (double) right.getProperty("offset", 0.0) == 48000.0
          && (double) right.getProperty("length", 0.0) == 48000.0,
          "split halves have correct start/offset/length");

    // join them back
    const auto joinRec = d.joinClips("t1", "c1", rightId);
    check(!joinRec.empty(), "contiguous halves join");
    const auto joined = d.clipVar("t1", "c1");
    check((double) joined.getProperty("length", 0.0) == 96000.0
          && !d.clipVar("t1", rightId).isObject(),
          "join restores original extent and removes the right id");

    // join must refuse non-contiguous clips (c1 and c2 are far apart)
    check(d.joinClips("t1", "c1", "c2").empty(), "non-contiguous join is refused");

    // slip clamps at zero
    d.slipClip("t1", "c1", 5000);
    check((double) d.clipVar("t1", "c1").getProperty("offset", -1.0) == 5000.0, "slip shifts offset");
    d.slipClip("t1", "c1", -99999);
    check((double) d.clipVar("t1", "c1").getProperty("offset", -1.0) == 0.0, "slip clamps at 0");

    d.setFade("t1", "c1", true, 256);
    check((double) d.clipVar("t1", "c1").getProperty("fadeIn", 0.0) == 256.0, "fade-in set");
}

static void testUndoEngine()
{
    section("5. Per-user undo: selective inverses, interleaved with a peer (P2)");

    // -- single replica: gesture coalescing + structural round-trips ---------
    {
        ProjectDoc d("alice");
        makeFixture(d);
        UndoEngine undo(d);

        // a drag gesture = many field writes, one undo step
        undo.beginGesture();
        undo.record(d.setClipField("t1", "c1", "start", (int64_t) 50000));
        undo.record(d.setClipField("t1", "c1", "start", (int64_t) 60000));
        undo.record(d.setClipField("t1", "c1", "start", (int64_t) 70000));
        undo.endGesture();
        auto r = undo.undo();
        check(r.applied == 1 && (double) d.clipVar("t1", "c1").getProperty("start", 0.0) == 48000.0,
              "coalesced drag undoes to pre-gesture start in one step");
        r = undo.redo();
        check((double) d.clipVar("t1", "c1").getProperty("start", 0.0) == 70000.0,
              "redo lands on the gesture's final value");

        // undo restores a removed clip's full plain-data snapshot
        undo.record(d.removeClip("t1", "c1"));
        check(!d.clipVar("t1", "c1").isObject(), "clip removed");
        undo.undo();
        const auto restored = d.clipVar("t1", "c1");
        check(restored.isObject()
              && (double) restored.getProperty("start", 0.0) == 70000.0
              && restored.getProperty("assetRef", "").toString() == "asset-guitar-di",
              "undo of remove restores the full clip (plain-data inverse)");

        // split -> undo -> redo round-trips
        undo.record(d.splitClip("t1", "c1", 100000));
        undo.undo();
        check((double) d.clipVar("t1", "c1").getProperty("length", 0.0) == 96000.0,
              "undo of split restores the original clip");
        undo.redo();
        check((double) d.clipVar("t1", "c1").getProperty("length", 0.0) == 30000.0,
              "redo of split re-applies both halves");
    }

    // -- two replicas: my undo never reverts the peer's interleaved edits ----
    {
        ProjectDoc a("alice"), b("bob");
        makeFixture(a);
        b.doc().applyUpdate(a.doc().diffSince(b.doc().stateVector()));
        UndoEngine undoA(a);

        // alice moves c1; bob concurrently changes its gain; both sync
        undoA.record(a.setClipField("t1", "c1", "start", (int64_t) 10000));
        b.setClipField("t1", "c1", "gain", -9.0);
        b.doc().applyUpdate(a.doc().diffSince(b.doc().stateVector()));
        a.doc().applyUpdate(b.doc().diffSince(a.doc().stateVector()));

        auto r = undoA.undo();
        b.doc().applyUpdate(a.doc().diffSince(b.doc().stateVector()));
        const auto c1a = a.clipVar("t1", "c1");
        check(r.applied == 1 && (double) c1a.getProperty("start", 0.0) == 48000.0,
              "alice's undo reverts her move");
        check((double) c1a.getProperty("gain", 0.0) == -9.0,
              "bob's interleaved gain edit survives alice's undo");
        check(a.canonicalJson() == b.canonicalJson(), "replicas converged after undo");

        // bob overwrites the same field alice edited; her undo must skip it
        undoA.record(a.setClipField("t1", "c1", "gain", -3.0));
        b.doc().applyUpdate(a.doc().diffSince(b.doc().stateVector()));
        b.setClipField("t1", "c1", "gain", -12.0);
        a.doc().applyUpdate(b.doc().diffSince(a.doc().stateVector()));
        r = undoA.undo();
        check(r.applied == 0 && r.skippedFields.size() == 1
              && (double) a.clipVar("t1", "c1").getProperty("gain", 0.0) == -12.0,
              "undo of a peer-overwritten field is a surfaced no-op");
    }
}

static void testTrackDeleteUndo()
{
    section("6. Track delete: selective inverse restores the whole subtree");
    ProjectDoc a("alice"), b("bob");
    makeFixture(a);
    a.addPluginSlot("t1", "fx1", "TestGain", "DAW", 1.0);
    a.setPluginParam("t1", "fx1", 0, 0.375);
    a.setMixer("t1", -4.5, 0.25);
    b.doc().applyUpdate(a.doc().diffSince(b.doc().stateVector()));

    UndoEngine undo(a);
    undo.record(a.removeTrack("t1"));
    check(!a.trackVar("t1").isObject() && a.toModel().tracks.size() == 1, "track deleted");

    auto r = undo.undo();
    check(r.applied == 1, "undo applied the track restore");
    const auto m = a.toModel();
    const TrackModel* t1 = nullptr;
    for (const auto& t : m.tracks) if (t.id == "t1") t1 = &t;
    check(t1 != nullptr && t1->clips.size() == 2
              && t1->chain.size() == 1 && t1->chain[0].id == "fx1"
              && t1->chain[0].params.count(0) && t1->chain[0].params.at(0) == 0.375
              && std::abs(t1->gainDb + 4.5f) < 1e-5f && std::abs(t1->pan - 0.25f) < 1e-5f,
          "restored track has clips, chain slot, params, and mixer intact");
    check(t1 != nullptr && !t1->clips.empty() && t1->clips[0].assetRef == "asset-guitar-di",
          "restored clips keep their asset refs");

    // redo removes it again; replicas converge through the whole cycle
    undo.redo();
    check(!a.trackVar("t1").isObject(), "redo re-deletes the track");
    undo.undo();
    b.doc().applyUpdate(a.doc().diffSince(b.doc().stateVector()));
    a.doc().applyUpdate(b.doc().diffSince(a.doc().stateVector()));
    check(a.canonicalJson() == b.canonicalJson(), "replicas converge after delete/undo/redo/undo");
}

static void testTrackFieldsU2()
{
    section("7. U2 track fields: color/name/mute/solo sync + undo");
    ProjectDoc a("alice"), b("bob");
    makeFixture(a);
    b.doc().applyUpdate(a.doc().diffSince(b.doc().stateVector()));
    UndoEngine undo(a);

    undo.record(a.setTrackField("t1", "color", "#e6194b"));
    undo.record(a.setTrackField("t1", "name", "Lead Gtr"));
    undo.record(a.setMuteSolo("t1", "mute", true));
    undo.record(a.setMuteSolo("t2", "solo", true));
    b.doc().applyUpdate(a.doc().diffSince(b.doc().stateVector()));

    const auto mb = b.toModel();
    const TrackModel* t1 = nullptr;
    const TrackModel* t2 = nullptr;
    for (const auto& t : mb.tracks) { if (t.id == "t1") t1 = &t; if (t.id == "t2") t2 = &t; }
    check(t1 && t1->colorHex == "#e6194b" && t1->name == "Lead Gtr" && t1->mute,
          "peer sees color, rename, and mute");
    check(t2 && t2->solo, "peer sees solo");

    // undo walks back: solo, mute, name, color (track-scope raw writes)
    undo.undo(); undo.undo(); undo.undo(); undo.undo();
    b.doc().applyUpdate(a.doc().diffSince(b.doc().stateVector()));
    const auto ma = a.toModel();
    for (const auto& t : ma.tracks)
        if (t.id == "t1")
            check(t.colorHex.empty() && t.name == "Guitar" && !t.mute,
                  "undo restores original name and clears color/mute",
                  t.name + "/" + t.colorHex);
    check(a.canonicalJson() == b.canonicalJson(), "replicas converged after U2 field undos");
}

static void testRoutingOpsU4()
{
    section("8. U4 routing ops: kind/output/sends sync + undo");
    ProjectDoc a("alice"), b("bob");
    makeFixture(a);
    a.addTrack("bus1", "Drum Bus", 10, "bus");
    a.addTrack("ret1", "Verb", 20, "return");
    b.doc().applyUpdate(a.doc().diffSince(b.doc().stateVector()));

    UndoEngine undo(a);
    undo.record(a.setTrackOutput("t1", "bus1"));
    undo.record(a.setSend("t1", "ret1", -12.0, false));
    b.doc().applyUpdate(a.doc().diffSince(b.doc().stateVector()));

    const auto mb = b.toModel();
    const TrackModel* t1 = nullptr;
    const TrackModel* bus = nullptr;
    const TrackModel* ret = nullptr;
    for (const auto& t : mb.tracks)
    {
        if (t.id == "t1") t1 = &t;
        if (t.id == "bus1") bus = &t;
        if (t.id == "ret1") ret = &t;
    }
    check(bus && bus->kind == TrackKind::Bus && ret && ret->kind == TrackKind::Return,
          "peer sees bus/return kinds");
    check(t1 && t1->output == "bus1", "peer sees output routing");
    check(t1 && t1->sends.size() == 1 && t1->sends[0].returnId == "ret1"
              && std::abs(t1->sends[0].levelDb + 12.0f) < 1e-5f && !t1->sends[0].preFader,
          "peer sees the send (level + post-fader)");

    // send level update + undo restores previous level
    undo.record(a.setSend("t1", "ret1", -3.0, true));
    undo.undo();
    auto ma = a.toModel();
    for (const auto& t : ma.tracks)
        if (t.id == "t1")
            check(t.sends.size() == 1 && std::abs(t.sends[0].levelDb + 12.0f) < 1e-5f
                      && !t.sends[0].preFader,
                  "undo restores prior send level + tap point");

    // undo the original send creation -> level nulled -> send disappears
    undo.undo();
    ma = a.toModel();
    for (const auto& t : ma.tracks)
        if (t.id == "t1")
            check(t.sends.empty(), "undo of send creation removes it from the model");
    undo.undo(); // output routing
    ma = a.toModel();
    for (const auto& t : ma.tracks)
        if (t.id == "t1")
            check(t.output.empty(), "undo restores routing to master");

    b.doc().applyUpdate(a.doc().diffSince(b.doc().stateVector()));
    a.doc().applyUpdate(b.doc().diffSince(a.doc().stateVector()));
    check(a.canonicalJson() == b.canonicalJson(), "replicas converged after routing undos");

    // track delete + undo preserves routing fields (restoreTrackVar)
    undo.record(a.setTrackOutput("t1", "bus1"));
    undo.record(a.setSend("t1", "ret1", -6.0, true));
    undo.record(a.removeTrack("t1"));
    undo.undo();
    ma = a.toModel();
    for (const auto& t : ma.tracks)
        if (t.id == "t1")
            check(t.output == "bus1" && t.sends.size() == 1 && t.sends[0].preFader,
                  "track-delete undo restores output + sends");
}

static void testMidiOpsU5()
{
    section("9. U5 MIDI: clip + note ops sync, undo, convergence");
    ProjectDoc a("alice"), b("bob");
    a.initProjectIfEmpty();
    a.addTrack("inst1", "Keys", 1, "instrument");
    b.doc().applyUpdate(a.doc().diffSince(b.doc().stateVector()));
    UndoEngine undo(a);

    undo.record(a.addMidiClip("inst1", "mc1", 48000, 96000));
    undo.record(a.addNote("inst1", "mc1", "n1", 60, 0, 24000, 100));
    undo.record(a.addNote("inst1", "mc1", "n2", 64, 24000, 24000, 80));
    b.doc().applyUpdate(a.doc().diffSince(b.doc().stateVector()));

    auto mb = b.toModel();
    const ClipModel* mc = nullptr;
    for (const auto& t : mb.tracks)
        for (const auto& c : t.clips)
            if (c.id == "mc1") mc = &c;
    check(mb.tracks.size() == 1 && mb.tracks[0].kind == TrackKind::Instrument,
          "peer sees the instrument track");
    check(mc != nullptr && mc->isMidi && mc->notes.size() == 2, "peer sees the MIDI clip + notes");
    check(mc && mc->notes[0].pitch == 60 && mc->notes[1].pitch == 64
              && mc->notes[1].start == 24000 && mc->notes[1].velocity == 80,
          "note fields round-trip");

    // move a note; undo restores; peer converges
    undo.record(a.setNoteField("inst1", "mc1", "n1", "start", 12000.0));
    undo.record(a.setNoteField("inst1", "mc1", "n1", "pitch", 62.0));
    undo.undo();
    undo.undo();
    b.doc().applyUpdate(a.doc().diffSince(b.doc().stateVector()));
    mb = b.toModel();
    for (const auto& t : mb.tracks)
        for (const auto& c : t.clips)
            if (c.id == "mc1")
                check(c.notes[0].start == 0 && c.notes[0].pitch == 60,
                      "note move/pitch undo restores original");

    // remove note -> undo restores full note
    undo.record(a.removeNote("inst1", "mc1", "n2"));
    auto m = a.toModel();
    for (const auto& t : m.tracks)
        for (const auto& c : t.clips)
            if (c.id == "mc1") check(c.notes.size() == 1, "note removed");
    undo.undo();
    m = a.toModel();
    for (const auto& t : m.tracks)
        for (const auto& c : t.clips)
            if (c.id == "mc1")
                check(c.notes.size() == 2 && c.notes[1].velocity == 80,
                      "undo of note delete restores the full note");

    // MIDI clip delete -> undo restores clip WITH its notes (nested restore)
    undo.record(a.removeClip("inst1", "mc1"));
    undo.undo();
    m = a.toModel();
    const ClipModel* restored = nullptr;
    for (const auto& t : m.tracks)
        for (const auto& c : t.clips)
            if (c.id == "mc1") restored = &c;
    check(restored != nullptr && restored->isMidi && restored->notes.size() == 2,
          "undo of MIDI-clip delete restores notes (nested snapshot)");

    b.doc().applyUpdate(a.doc().diffSince(b.doc().stateVector()));
    a.doc().applyUpdate(b.doc().diffSince(a.doc().stateVector()));
    check(a.canonicalJson() == b.canonicalJson(), "replicas converged after MIDI ops");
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
    testModelOrderStability();
    testClipOps();
    testUndoEngine();
    testTrackDeleteUndo();
    testTrackFieldsU2();
    testRoutingOpsU4();
    testMidiOpsU5();

    std::printf("\n%s\n", failures == 0 ? "ALL CHECKS PASSED" : "SOME CHECKS FAILED");
    return failures == 0 ? 0 : 1;
}
