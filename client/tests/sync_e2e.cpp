// Live end-to-end walking-skeleton test (P1 exit criterion, minus UI):
// this C++ client and a JS peer (server/test/e2e-peer.mjs) hold a real
// conversation through the actual sync server — ops both ways, presence,
// convergence — and the merged doc drives the C1 snapshot path to audio.
//
// Orchestration (see client/tests/run_e2e.sh):
//   node src/server.ts <port>   (background)
//   sync_e2e <port> &  node test/e2e-peer.mjs <port>
//
// The two clients synchronize by observing each other's effects, not by
// timing: each side polls its replica until the other's edit is visible.

#include "../crdt/ProjectDoc.h"
#include "../net/SyncSession.h"
#include "../engine/Compiler.h"
#include "../engine/Engine.h"

#include <cstdio>
#include <thread>

using namespace daw::crdt;
using namespace daw::engine;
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
    const int port = argc > 1 ? atoi(argv[1]) : 8765;
    std::printf("P1 live sync end-to-end (C++ client vs JS peer via server :%d)\n", port);

    ProjectDoc project("cpp-user");
    SyncSession session(project);

    bool sawRemoteChange = false;
    session.onRemoteChange = [&] { sawRemoteChange = true; };

    check(session.connect("127.0.0.1", port, "e2e", "dev"), "TCP+WS handshake with sync server");

    const auto deadline = [&](int ms) { return juce::Time::getMillisecondCounter() + (uint32_t) ms; };
    const auto pollUntil = [&](const char* label, int ms, const std::function<bool()>& done) {
        const auto t = deadline(ms);
        while (juce::Time::getMillisecondCounter() < t)
        {
            session.poll();
            if (done()) { check(true, label); return true; }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        check(false, label, "timeout");
        return false;
    };

    if (!pollUntil("control welcome received", 5000, [&] { return session.isConnected(); }))
        return 1;
    check(session.color().isNotEmpty(), "server assigned a presence color",
          session.color().toStdString());

    // author the C++ side of the arrangement and push it
    project.initProjectIfEmpty();
    project.addTrack("t-cpp", "Guitar", 1.0);
    project.addClip("t-cpp", "c-cpp", "asset-gtr", 48000, 96000);
    session.flushLocal();

    // JS peer joins, sees our track, adds its own + presence
    pollUntil("JS peer's track arrived via ops channel", 15000, [&] {
        for (const auto& t : project.toModel().tracks)
            if (t.id == "t-js") return true;
        return false;
    });
    check(sawRemoteChange, "remote-change callback fired for peer ops");
    pollUntil("JS peer presence (cursor on t-js) arrived", 5000, [&] {
        const auto it = session.peers().find("js-peer");
        return it != session.peers().end()
               && it->second.lastMessage.getProperty("cursor", juce::var())
                      .getProperty("trackId", "").toString() == "t-js";
    });

    // edit the track the JS peer created — cross-author mutation
    project.setMixer("t-js", -6.0, 0.0);
    session.flushLocal();

    // lock dance: hold c-cpp so the JS peer gets denied on it (C2 lock channel)
    session.sendLock("acquire", "c-cpp");
    pollUntil("own lock on c-cpp granted", 5000, [&] {
        const auto it = session.locks().find("c-cpp");
        return it != session.locks().end() && it->second == "cpp-user";
    });

    // JS verifies our edit and acks through the doc itself
    pollUntil("JS peer acked via meta.jsDone", 15000, [&] {
        Branch* root = project.doc().rootMap("project");
        YTransaction* txn = project.doc().readTxn();
        Branch* meta = YrsDoc::childMap(root, txn, "meta");
        const std::string v = meta ? YrsDoc::jsonAt(meta, txn, "jsDone") : "";
        YrsDoc::closeTxn(txn);
        return v == "true";
    });

    // JS acquired its own lock during the dance; it must be visible here
    pollUntil("JS peer's lock on c-js-obj visible", 5000, [&] {
        const auto it = session.locks().find("c-js-obj");
        return it != session.locks().end() && it->second == "js-peer";
    });
    session.sendLock("release", "c-cpp");

    // JS disconnects after acking — its lock must be freed by the server
    pollUntil("peer disconnect frees its lock", 10000, [&] {
        session.poll();
        return session.locks().find("c-js-obj") == session.locks().end();
    });

    // the merged, live-synced doc drives audio through the C1 snapshot path
    SampleCache cache;
    auto buf = std::make_shared<juce::AudioBuffer<float>>(1, 48000);
    for (int i = 0; i < 48000; ++i) buf->setSample(0, i, 0.5f);
    cache.put("asset-gtr", std::move(buf));
    SnapshotExchange exchange;
    Engine engine(exchange);
    Compiler compiler(cache, exchange);
    compiler.compileAndPublish(project.toModel());

    std::vector<float> l(256), r(256);
    float* out[2] = { l.data(), r.data() };
    engine.transport().playing = true;
    engine.transport().seek(48000);
    engine.render(out, 2, 256);
    check(std::abs(l[0] - 0.5f) < 1e-5f, "live-synced arrangement renders audio",
          "L=" + std::to_string(l[0]));
    exchange.rtStopped();

    session.disconnect();
    std::printf("\n%s\n", failures == 0 ? "ALL CHECKS PASSED" : "SOME CHECKS FAILED");
    return failures == 0 ? 0 : 1;
}
