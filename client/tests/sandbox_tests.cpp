// P4 sandbox tests: SHM audio bridge correctness against the real TestGain
// VST3 in a real child process, param control, state round-trip, latency
// reporting, kill -9 crash isolation, and restart-with-state-restore.
//
// Usage: sandbox_tests <plugin_host binary> <TestGain.vst3 path>

#include "../plugins/PluginProxy.h"
#include <juce_events/juce_events.h>
#include <cmath>
#include <csignal>
#include <cstdio>

using namespace daw::plugins;

static int failures = 0;
static void check(bool cond, const char* label, const std::string& detail = {})
{
    if (!cond) ++failures;
    std::printf("  [%s] %s%s%s\n", cond ? "PASS" : "FAIL", label,
                detail.empty() ? "" : " — ", detail.c_str());
}

// run one constant-value block through the proxy, return output sample 0
static float runBlock(PluginProxy& p, float value, int n = 512)
{
    std::vector<float> l((size_t) n, value), r((size_t) n, value);
    float* chans[2] = { l.data(), r.data() };
    p.process(chans, 2, n);
    return l[0];
}

int main(int argc, char** argv)
{
    if (argc < 3) { std::printf("usage: sandbox_tests <plugin_host> <TestGain.vst3>\n"); return 2; }
    juce::ScopedJuceInitialiser_GUI init;
    const juce::File hostBin { juce::String(argv[1]) };
    const juce::String bundle { argv[2] };
    std::printf("P4 sandbox tests (host=%s)\n", hostBin.getFileName().toRawUTF8());

    PluginProxy proxy(hostBin, "VST3", bundle);
    check(proxy.launch(48000.0, 2048), "sandbox launches and reports ready");
    check(proxy.paramsInfo().size() >= 3, "param list arrived with ready event",
          "params=" + std::to_string((int) proxy.paramsInfo().size()));

    // 1. audio through the bridge: unity gain passes through
    const float dry = runBlock(proxy, 0.5f);
    check(std::abs(dry - 0.5f) < 1e-5f, "unity gain passes through the SHM bridge",
          "out=" + std::to_string(dry));

    // 2. param control: gain -6 dB (normalized (−6+24)/48 = 0.375)
    check(proxy.setParam(0, 0.375), "param set over control channel");
    juce::Thread::sleep(50); // param reaches the processor on its audio thread
    runBlock(proxy, 0.5f);   // one block to flush
    const float wet = runBlock(proxy, 0.5f);
    check(std::abs(wet - 0.5f * std::pow(10.0f, -6.0f / 20.0f)) < 1e-3f,
          "gain param audible through the bridge", "out=" + std::to_string(wet));

    // 3. state round-trip through the sandbox
    const juce::String state = proxy.getStateB64();
    check(state.isNotEmpty(), "getState returns a blob");
    check(proxy.setParam(0, 0.5), "reset gain to 0 dB");
    juce::Thread::sleep(50);
    runBlock(proxy, 0.5f);
    check(std::abs(runBlock(proxy, 0.5f) - 0.5f) < 1e-3f, "gain back at unity");
    check(proxy.setStateB64(state), "setState restores the -6 dB blob");
    juce::Thread::sleep(50);
    runBlock(proxy, 0.5f);
    const float restored = runBlock(proxy, 0.5f);
    check(std::abs(restored - 0.5f * std::pow(10.0f, -6.0f / 20.0f)) < 1e-3f,
          "restored state is audible (blob actually applied)");

    // 4. latency report for PDC: latency param -> shm-reported latency
    int latIndex = -1; // wrapper may reorder params; find by name
    if (auto* arr = proxy.paramsInfo().getArray())
        for (const auto& p : *arr)
            if (p.getProperty("name", "").toString() == "Latency")
                latIndex = (int) p.getProperty("index", -1);
    check(latIndex >= 0, "found Latency param by name", "idx=" + std::to_string(latIndex));
    proxy.setParam(latIndex, 256.0 / 4096.0);
    juce::Thread::sleep(50);
    for (int i = 0; i < 3; ++i) runBlock(proxy, 0.0f);
    check(proxy.latencySamples() == 256, "plugin latency reported through shm",
          "lat=" + std::to_string(proxy.latencySamples()));

    // 5. kill -9: the sandbox dies, the client must not even hiccup
    const juce::String preCrashState = proxy.getStateB64();
    // find the child's pid via pgrep on our shm name... simpler: kill by name
    system("pkill -9 -f 'plugin_host.*daw-plg' 2>/dev/null");
    juce::Thread::sleep(100);

    const float afterKill = runBlock(proxy, 0.5f); // deadline miss -> dry
    check(std::abs(afterKill - 0.5f) < 1e-6f,
          "killed sandbox = dry passthrough, no crash, no hang");
    proxy.checkHealth();
    check(proxy.state() == PluginProxy::State::Dead, "health check flags the dead sandbox");
    check(proxy.missedBlocks() > 0, "missed blocks counted",
          std::to_string((int) proxy.missedBlocks()));

    // 6. restart with last-known state (the chip's action)
    check(proxy.restart(preCrashState), "restart relaunches the sandbox");
    juce::Thread::sleep(50);
    runBlock(proxy, 0.5f);
    const float afterRestart = runBlock(proxy, 0.5f);
    check(std::abs(afterRestart - 0.5f * std::pow(10.0f, -6.0f / 20.0f)) < 1e-3f,
          "state restored after restart (peer hears the same plugin)",
          "out=" + std::to_string(afterRestart));

    proxy.shutdown();

    // optional 4th arg: a real-world plugin bundle (Archetype) smoke test —
    // launch, process, capture state. No exact DSP assertions (it's an amp
    // sim), just that the sandbox machinery holds for production plugins.
    if (argc > 3)
    {
        const juce::String realBundle { argv[3] };
        std::printf("\n-- real-plugin smoke: %s --\n",
                    juce::File(realBundle).getFileNameWithoutExtension().toRawUTF8());
        PluginProxy real(hostBin, "VST3", realBundle);
        check(real.launch(48000.0, 2048), "real plugin launches sandboxed");
        std::vector<float> l(512, 0.1f), r(512, 0.1f);
        float* chans[2] = { l.data(), r.data() };
        real.process(chans, 2, 512);
        real.process(chans, 2, 512);
        check(real.missedBlocks() == 0, "real plugin met the RT deadline",
              "missed=" + std::to_string((int) real.missedBlocks()));
        const auto st = real.getStateB64();
        check(st.length() > 100, "real plugin state captured through sandbox",
              "b64Len=" + std::to_string(st.length()));
        check(real.setStateB64(st), "real plugin state restores through sandbox");
        real.shutdown();
    }

    std::printf("\n%s\n", failures == 0 ? "ALL CHECKS PASSED" : "SOME CHECKS FAILED");
    return failures == 0 ? 0 : 1;
}
