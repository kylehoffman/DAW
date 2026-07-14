// P1 engine core tests: render correctness, RT-safety (no allocation on the
// render path), loop transport, placeholder clips, and a publish-storm
// reclamation test of the hazard-pointer SnapshotExchange.

#include "../engine/Compiler.h"
#include "../engine/Engine.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <new>
#include <thread>

using namespace daw::engine;

// ---------------------------------------------------------------- alloc trap
// Global new/delete instrumented with a thread-local "RT" flag: any
// allocation on a thread that has armed the trap is a test failure.
static thread_local bool tlAllocTrapArmed = false;
static std::atomic<uint64_t> gTrappedAllocs { 0 };

void* operator new(std::size_t size)
{
    if (tlAllocTrapArmed) gTrappedAllocs.fetch_add(1, std::memory_order_relaxed);
    if (void* p = std::malloc(size)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept
{
    if (tlAllocTrapArmed) gTrappedAllocs.fetch_add(1, std::memory_order_relaxed);
    std::free(p);
}
void operator delete(void* p, std::size_t) noexcept { operator delete(p); }

// ------------------------------------------------------------------- helpers
static int failures = 0;
static void check(bool cond, const char* label, const std::string& detail = {})
{
    if (!cond) ++failures;
    std::printf("  [%s] %s%s%s\n", cond ? "PASS" : "FAIL", label,
                detail.empty() ? "" : " — ", detail.c_str());
}
static void section(const char* t) { std::printf("\n=== %s ===\n", t); }

static AudioSource constantBuffer(int channels, int samples, float value)
{
    auto b = std::make_shared<juce::AudioBuffer<float>>(channels, samples);
    for (int ch = 0; ch < channels; ++ch)
        for (int i = 0; i < samples; ++i)
            b->setSample(ch, i, value);
    return b;
}

struct RenderRig
{
    SampleCache cache;
    SnapshotExchange exchange;
    Engine engine { exchange };
    Compiler compiler { cache, exchange };

    std::vector<float> left, right;
    float* outPtrs[2];

    explicit RenderRig(int blockSize) : left((size_t) blockSize, 0.0f), right((size_t) blockSize, 0.0f)
    {
        outPtrs[0] = left.data();
        outPtrs[1] = right.data();
    }

    void render(int numSamples)
    {
        engine.render(outPtrs, 2, numSamples);
    }
};

// -------------------------------------------------------------------- tests
static void testRenderCorrectness()
{
    section("1. Render correctness: gain, pan, fades, mixing");
    RenderRig rig(256);
    rig.cache.put("assetA", constantBuffer(1, 48000, 0.5f)); // mono constant 0.5

    ProjectModel m;
    TrackModel t;
    t.id = "t1"; t.ord = 1; t.gainDb = 0; t.pan = 0;
    ClipModel c;
    c.id = "c1"; c.assetRef = "assetA"; c.start = 0; c.offset = 0; c.length = 48000; c.gainDb = 0;
    t.clips.push_back(c);
    m.tracks.push_back(t);
    rig.compiler.compileAndPublish(m);

    rig.engine.transport().playing = true;
    rig.engine.transport().seek(0);
    rig.render(256);

    // center pan equal-power: cos(45°)*√2 = 1.0 per side → 0.5 both channels
    check(std::abs(rig.left[0] - 0.5f) < 1e-5f && std::abs(rig.right[0] - 0.5f) < 1e-5f,
          "center pan unity: both channels at source level",
          "L=" + std::to_string(rig.left[0]) + " R=" + std::to_string(rig.right[0]));

    // hard-left pan: L = source * √2 * cos(0) = √2·0.5, R = 0
    m.tracks[0].pan = -1.0f;
    rig.compiler.compileAndPublish(m);
    rig.engine.transport().seek(0);
    rig.render(256);
    check(std::abs(rig.left[0] - 0.5f * std::sqrt(2.0f)) < 1e-4f && std::abs(rig.right[0]) < 1e-6f,
          "hard-left equal-power pan (+3 dB on L, silence on R)");

    // clip gain -6 dB ≈ ×0.5012
    m.tracks[0].pan = 0.0f;
    m.tracks[0].clips[0].gainDb = -6.0f;
    rig.compiler.compileAndPublish(m);
    rig.engine.transport().seek(0);
    rig.render(256);
    check(std::abs(rig.left[0] - 0.5f * dbToLinear(-6.0f)) < 1e-4f, "clip gain applied");

    // linear fade-in over 100 samples: sample 50 at half the post-gain level
    m.tracks[0].clips[0].gainDb = 0.0f;
    m.tracks[0].clips[0].fadeInSamples = 100;
    rig.compiler.compileAndPublish(m);
    rig.engine.transport().seek(0);
    rig.render(256);
    check(std::abs(rig.left[0]) < 1e-6f, "fade-in starts at silence");
    check(std::abs(rig.left[50] - 0.25f) < 1e-4f, "fade-in midpoint at half level",
          "s50=" + std::to_string(rig.left[50]));
    check(std::abs(rig.left[200] - 0.5f) < 1e-5f, "post-fade at full level");

    // two overlapping clips on separate tracks sum
    m.tracks[0].clips[0].fadeInSamples = 0;
    TrackModel t2 = m.tracks[0];
    t2.id = "t2"; t2.ord = 2; t2.clips[0].id = "c2";
    m.tracks.push_back(t2);
    rig.compiler.compileAndPublish(m);
    rig.engine.transport().seek(0);
    rig.render(256);
    check(std::abs(rig.left[0] - 1.0f) < 1e-5f, "two tracks sum on the master bus");
}

static void testTransportAndLoop()
{
    section("2. Transport: positioning and loop wrap");
    RenderRig rig(256);
    rig.cache.put("ramp", [] {
        auto b = std::make_shared<juce::AudioBuffer<float>>(1, 1000);
        for (int i = 0; i < 1000; ++i) b->setSample(0, i, (float) i);
        return AudioSource(std::move(b));
    }());

    ProjectModel m;
    TrackModel t; t.id = "t1"; t.ord = 1;
    ClipModel c; c.id = "c1"; c.assetRef = "ramp"; c.start = 0; c.length = 1000;
    t.clips.push_back(c);
    m.tracks.push_back(t);
    m.loopEnabled = true; m.loopStart = 100; m.loopEnd = 200;
    rig.compiler.compileAndPublish(m);

    rig.engine.transport().playing = true;
    rig.engine.transport().seek(150);
    rig.render(256); // 150..200, wrap to 100, 100..200, wrap, 100..206

    // mono source at center pan renders at unity (verified in test 1)
    check(std::abs(rig.left[0] - 150.0f) < 1e-2f, "starts at seek position",
          "s0=" + std::to_string(rig.left[0]));
    check(std::abs(rig.left[50] - 100.0f) < 1e-2f, "wraps to loop start at loop end");
    check(std::abs(rig.left[150] - 100.0f) < 1e-2f, "wraps repeatedly within one block");
    const int64_t endPos = rig.engine.transport().position.load();
    check(endPos == 106, "position lands mid-loop correctly", "pos=" + std::to_string(endPos));

    // clip not yet synced (null source) renders silence, no crash
    m.tracks[0].clips[0].assetRef = "missing-asset";
    rig.compiler.compileAndPublish(m);
    rig.engine.transport().seek(150);
    rig.render(256);
    check(rig.left[0] == 0.0f, "placeholder clip (asset not yet synced) is silent");
}

static void testRtSafety()
{
    section("3. RT-safety: zero allocations on the render path");
    RenderRig rig(512);
    rig.cache.put("assetA", constantBuffer(2, 48000, 0.25f));

    ProjectModel m;
    for (int ti = 0; ti < 16; ++ti)
    {
        TrackModel t; t.id = "t" + std::to_string(ti); t.ord = ti;
        for (int ci = 0; ci < 8; ci++)
        {
            ClipModel c;
            c.id = t.id + "c" + std::to_string(ci);
            c.assetRef = "assetA"; c.start = ci * 6000; c.length = 6000;
            c.fadeInSamples = 64; c.fadeOutSamples = 64;
            t.clips.push_back(c);
        }
        m.tracks.push_back(t);
    }
    rig.compiler.compileAndPublish(m);
    rig.engine.transport().playing = true;
    rig.engine.transport().seek(0);

    gTrappedAllocs.store(0);
    tlAllocTrapArmed = true;
    for (int block = 0; block < 200; ++block)
        rig.render(512);
    tlAllocTrapArmed = false;

    check(gTrappedAllocs.load() == 0, "no new/delete in 200 callbacks (16 tracks × 8 clips)",
          std::to_string(gTrappedAllocs.load()) + " trapped");
}

static void testPublishStormReclamation()
{
    section("4. Publish storm: hazard-pointer reclamation under churn");
    const int64_t liveBefore = SnapshotCounters::live.load();

    {
        SampleCache cache;
        cache.put("assetA", constantBuffer(1, 48000, 0.1f));
        SnapshotExchange exchange;
        Engine engine(exchange);
        Compiler compiler(cache, exchange);

        ProjectModel m;
        TrackModel t; t.id = "t1"; t.ord = 1;
        ClipModel c; c.id = "c1"; c.assetRef = "assetA"; c.start = 0; c.length = 48000;
        t.clips.push_back(c);
        m.tracks.push_back(t);

        std::atomic<bool> stop { false };
        std::atomic<uint64_t> renders { 0 };
        std::atomic<uint64_t> allocsInRt { 0 };

        std::thread rt([&] {
            std::vector<float> l(128, 0.0f), r(128, 0.0f);
            float* out[2] = { l.data(), r.data() };
            engine.transport().playing = true;
            gTrappedAllocs.store(0);
            tlAllocTrapArmed = true;
            while (!stop.load(std::memory_order_acquire))
            {
                engine.render(out, 2, 128);
                renders.fetch_add(1, std::memory_order_relaxed);
            }
            tlAllocTrapArmed = false;
            allocsInRt.store(gTrappedAllocs.load());
        });

        // storm: 50k publishes as fast as the message thread can go
        uint64_t lastVersion = 0;
        for (int i = 0; i < 50000; ++i)
        {
            m.tracks[0].clips[0].gainDb = (float) (i % 24) - 12.0f;
            lastVersion = compiler.compileAndPublish(m);
        }
        stop.store(true, std::memory_order_release);
        rt.join();
        exchange.rtStopped();

        std::printf("  50k publishes vs %llu renders; deferred now: %zu\n",
                    (unsigned long long) renders.load(), exchange.deferredCount());
        check(allocsInRt.load() == 0, "zero allocations on render thread during storm",
              std::to_string(allocsInRt.load()) + " trapped");
        check(engine.lastRenderedVersion() <= lastVersion, "rendered version never exceeds published");
        check(exchange.deferredCount() == 0, "no snapshots stuck in deferred list after rtStopped");
        check(SnapshotCounters::live.load() == liveBefore + 1, // +1 = exchange's current
              "exactly one snapshot live before exchange teardown",
              "live=" + std::to_string(SnapshotCounters::live.load() - liveBefore));
    }

    check(SnapshotCounters::live.load() == liveBefore,
          "all snapshots reclaimed after exchange teardown (no leaks, no double-frees)",
          "live delta=" + std::to_string(SnapshotCounters::live.load() - liveBefore));
}

int main()
{
    std::printf("P1 engine core tests\n");
    testRenderCorrectness();
    testTransportAndLoop();
    testRtSafety();
    testPublishStormReclamation();
    std::printf("\n%s\n", failures == 0 ? "ALL CHECKS PASSED" : "SOME CHECKS FAILED");
    return failures == 0 ? 0 : 1;
}
