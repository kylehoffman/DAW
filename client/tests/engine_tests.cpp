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

static void testPerTrackMonitor()
{
    section("5. Per-track LIVE monitor: input through the chain (§4.4)");

    struct HalfGain : RtProcessor
    {
        void process(float* const* ch, int numChannels, int n) override
        {
            for (int c = 0; c < numChannels; ++c)
                juce::FloatVectorOperations::multiply(ch[c], 0.5f, n);
        }
    };
    HalfGain half;

    RenderRig rig(256);
    rig.cache.put("assetA", constantBuffer(1, 48000, 0.2f));

    ProjectModel m;
    TrackModel mon;  mon.id = "mon";  mon.ord = 1;
    ClipModel c; c.id = "c1"; c.assetRef = "assetA"; c.start = 0; c.length = 48000;
    mon.clips.push_back(c);
    PluginSlotModel slot; slot.id = "fx"; slot.ord = 1;
    mon.chain.push_back(slot);
    TrackModel other; other.id = "other"; other.ord = 2; // no chain, no monitor
    ClipModel c2 = c; c2.id = "c2";
    other.clips.push_back(c2);
    m.tracks.push_back(mon);
    m.tracks.push_back(other);

    rig.compiler.resolveProcessor = [&](const std::string& id) -> RtProcessor* {
        return id == "fx" ? &half : nullptr;
    };
    rig.compiler.resolveLatency = [](const std::string&) { return 0; };
    rig.compiler.isMonitored = [](const TrackModel& t) { return t.id == "mon"; };
    rig.compiler.compileAndPublish(m);

    std::vector<float> live(256, 0.4f); // "guitar" input, one channel
    const float* ins[1] = { live.data() };

    // playing: monitored track = (clip 0.2 + input 0.4) * chain 0.5 = 0.3;
    // other track = clip 0.2 untouched by input; both center pan unity
    rig.engine.transport().playing = true;
    rig.engine.transport().seek(0);
    rig.engine.setLiveInput(ins, 1);
    rig.render(256);
    rig.engine.setLiveInput(nullptr, 0);
    check(std::abs(rig.left[0] - (0.3f + 0.2f)) < 1e-5f,
          "input mixes into the monitored track's chain only",
          "L=" + std::to_string(rig.left[0]));

    // no live input set: same snapshot renders clips only
    rig.engine.transport().seek(0);
    rig.render(256);
    check(std::abs(rig.left[0] - (0.1f + 0.2f)) < 1e-5f,
          "without live input the monitored chain hears clips only");

    // transport STOPPED: monitor path still runs (noodling without playback)
    rig.engine.transport().playing = false;
    rig.engine.setLiveInput(ins, 1);
    rig.render(256);
    rig.engine.setLiveInput(nullptr, 0);
    check(std::abs(rig.left[0] - 0.2f) < 1e-5f,
          "stopped transport: input->chain audible (0.4*0.5), clips silent",
          "L=" + std::to_string(rig.left[0]));

    // RT-safety of the monitor path
    gTrappedAllocs.store(0);
    tlAllocTrapArmed = true;
    rig.engine.setLiveInput(ins, 1);
    for (int i = 0; i < 50; ++i) rig.render(256);
    rig.engine.setLiveInput(nullptr, 0);
    tlAllocTrapArmed = false;
    check(gTrappedAllocs.load() == 0, "monitor path allocates nothing",
          std::to_string(gTrappedAllocs.load()) + " trapped");
}

static void testPeakCache()
{
    section("6. Waveform peak cache (U1)");
    SampleCache cache;
    // 2048 samples: bucket 0 ramps 0..+1, bucket 1 constant -0.5,
    // buckets 2-3 alternate ±0.25
    auto b = std::make_shared<juce::AudioBuffer<float>>(1, 2048);
    for (int i = 0; i < 512; ++i) b->setSample(0, i, (float) i / 511.0f);
    for (int i = 512; i < 1024; ++i) b->setSample(0, i, -0.5f);
    for (int i = 1024; i < 2048; ++i) b->setSample(0, i, (i % 2) ? 0.25f : -0.25f);
    cache.put("wave", std::move(b));

    const auto peaks = cache.peaksFor("wave");
    check(peaks != nullptr && peaks->buckets.size() == 4, "4 buckets at 512:1");
    check(peaks->buckets[0].first == 0.0f && peaks->buckets[0].second == 1.0f,
          "ramp bucket min/max");
    check(peaks->buckets[1].first == -0.5f && peaks->buckets[1].second == -0.5f,
          "constant bucket collapses");
    check(peaks->buckets[2] == std::make_pair(-0.25f, 0.25f), "alternating bucket");
    check(cache.peaksFor("missing") == nullptr, "placeholder assets have no peaks");
}

static void testMuteSolo()
{
    section("7. Mute / solo compile semantics (U2)");
    RenderRig rig(256);
    rig.cache.put("assetA", constantBuffer(1, 48000, 0.5f));

    ProjectModel m;
    for (int i = 0; i < 2; ++i)
    {
        TrackModel t;
        t.id = "t" + std::to_string(i + 1);
        t.ord = i + 1;
        ClipModel c;
        c.id = t.id + "c";
        c.assetRef = "assetA";
        c.start = 0;
        c.length = 48000;
        t.clips.push_back(c);
        m.tracks.push_back(t);
    }
    rig.engine.transport().playing = true;

    // both audible: two center-pan unity tracks sum to 1.0
    rig.compiler.compileAndPublish(m);
    rig.engine.transport().seek(0);
    rig.render(256);
    check(std::abs(rig.left[0] - 1.0f) < 1e-5f, "baseline: both tracks sum");

    // mute t1: only t2 remains
    m.tracks[0].mute = true;
    rig.compiler.compileAndPublish(m);
    rig.engine.transport().seek(0);
    rig.render(256);
    check(std::abs(rig.left[0] - 0.5f) < 1e-5f, "mute silences that track's output");

    // solo t1 (still muted): mute wins on t1, and solo implies t2 muted -> silence
    m.tracks[0].solo = true;
    rig.compiler.compileAndPublish(m);
    rig.engine.transport().seek(0);
    rig.render(256);
    check(rig.left[0] == 0.0f, "solo+mute on same track: mute wins; non-solo muted");

    // un-mute t1: solo keeps only t1
    m.tracks[0].mute = false;
    rig.compiler.compileAndPublish(m);
    rig.engine.transport().seek(0);
    rig.render(256);
    check(std::abs(rig.left[0] - 0.5f) < 1e-5f, "solo keeps only the soloed track");
}

static void testMetering()
{
    section("8. RT metering: peak-hold consume (U3)");
    RenderRig rig(256);
    rig.cache.put("assetA", constantBuffer(1, 48000, 0.5f));

    ProjectModel m;
    TrackModel t; t.id = "t1"; t.ord = 1;
    ClipModel c; c.id = "c1"; c.assetRef = "assetA"; c.start = 0; c.length = 48000;
    t.clips.push_back(c);
    m.tracks.push_back(t);
    rig.compiler.compileAndPublish(m);

    rig.engine.transport().playing = true;
    rig.engine.transport().seek(0);
    rig.render(256);

    const float trackPeak = rig.engine.consumeTrackPeak(0);
    const float masterPeak = rig.engine.consumeMasterPeak();
    check(std::abs(trackPeak - 0.5f) < 1e-3f, "track peak ≈ source level (unity, center)",
          std::to_string(trackPeak));
    check(std::abs(masterPeak - 0.5f) < 1e-3f, "master peak matches the mono mix");
    check(rig.engine.consumeTrackPeak(0) == 0.0f, "consume resets the hold");
    check(rig.engine.consumeTrackPeak(63) == 0.0f && rig.engine.consumeTrackPeak(999) == 0.0f,
          "out-of-range indices are safe");

    // silence after stop: no stale peaks
    rig.engine.transport().playing = false;
    rig.render(256);
    check(rig.engine.consumeTrackPeak(0) == 0.0f, "stopped transport meters at zero");
}

static void testRoutingGraph()
{
    section("9. U4 routing graph: buses, sends, graph PDC");

    struct HalfGainProc : RtProcessor
    {
        void process(float* const* ch, int n, int ns) noexcept override
        {
            for (int c = 0; c < n; ++c)
                juce::FloatVectorOperations::multiply(ch[c], 0.5f, ns);
        }
    };
    struct DelayProc : RtProcessor // pure latency of `lat` samples
    {
        explicit DelayProc(int lat) : lat_(lat), buf_(2, lat + 4096) { buf_.clear(); }
        void process(float* const* ch, int n, int ns) noexcept override
        {
            for (int c = 0; c < juce::jmin(n, 2); ++c)
                for (int i = 0; i < ns; ++i)
                {
                    buf_.setSample(c, (int) ((w_ + i) % buf_.getNumSamples()), ch[c][i]);
                    const int r = (int) ((w_ + i - lat_ + buf_.getNumSamples()) % buf_.getNumSamples());
                    ch[c][i] = buf_.getSample(c, r);
                }
            w_ = (w_ + ns) % buf_.getNumSamples();
        }
        int lat_;
        juce::AudioBuffer<float> buf_;
        int w_ = 0;
    };

    // -- 1. audio -> bus with a half-gain chain -> master ----------------------
    {
        RenderRig rig(256);
        rig.cache.put("assetA", constantBuffer(1, 48000, 0.5f));
        HalfGainProc busFx;

        ProjectModel m;
        TrackModel t; t.id = "t1"; t.ord = 1; t.output = "bus1";
        ClipModel c; c.id = "c1"; c.assetRef = "assetA"; c.start = 0; c.length = 48000;
        t.clips.push_back(c);
        TrackModel bus; bus.id = "bus1"; bus.ord = 1; bus.kind = TrackKind::Bus;
        PluginSlotModel slot; slot.id = "busfx"; slot.ord = 1;
        bus.chain.push_back(slot);
        m.tracks.push_back(bus); // deliberately BEFORE t1: topo sort must fix
        m.tracks.push_back(t);

        rig.compiler.resolveProcessor = [&](const std::string& id) -> RtProcessor* {
            return id == "busfx" ? &busFx : nullptr;
        };
        rig.compiler.compileAndPublish(m);
        rig.engine.transport().playing = true;
        rig.engine.transport().seek(0);
        rig.render(256);
        check(std::abs(rig.left[0] - 0.25f) < 1e-5f,
              "audio -> bus chain -> master (0.5 clip x 0.5 bus fx)",
              "L=" + std::to_string(rig.left[0]));

        // bus fader halves again
        m.tracks[0].gainDb = -6.0206f; // ~x0.5
        rig.compiler.compileAndPublish(m);
        rig.engine.transport().seek(0);
        rig.render(256);
        check(std::abs(rig.left[0] - 0.125f) < 1e-3f, "bus fader applies to the summed group");
        rig.exchange.rtStopped();
    }

    // -- 2. post- vs pre-fader sends -------------------------------------------
    {
        RenderRig rig(256);
        rig.cache.put("assetA", constantBuffer(1, 48000, 0.5f));

        ProjectModel m;
        TrackModel t; t.id = "t1"; t.ord = 1;
        ClipModel c; c.id = "c1"; c.assetRef = "assetA"; c.start = 0; c.length = 48000;
        t.clips.push_back(c);
        t.gainDb = -6.0206f; // fader x0.5
        t.sends.push_back({ "ret1", 0.0f, false }); // post-fader, unity level
        TrackModel ret; ret.id = "ret1"; ret.ord = 1; ret.kind = TrackKind::Return;
        m.tracks.push_back(t);
        m.tracks.push_back(ret);

        rig.compiler.compileAndPublish(m);
        rig.engine.transport().playing = true;
        rig.engine.transport().seek(0);
        rig.render(256);
        // dry 0.25 + post-fader send 0.25 (echoed dry through empty return)
        check(std::abs(rig.left[0] - 0.5f) < 1e-3f,
              "post-fader send doubles through an empty return",
              "L=" + std::to_string(rig.left[0]));

        m.tracks[0].sends[0].preFader = true;
        rig.compiler.compileAndPublish(m);
        rig.engine.transport().seek(0);
        rig.render(256);
        // dry 0.25 + PRE-fader send 0.5 (ignores the -6 dB fader)
        check(std::abs(rig.left[0] - 0.75f) < 1e-3f,
              "pre-fader send ignores the track fader",
              "L=" + std::to_string(rig.left[0]));
        rig.exchange.rtStopped();
    }

    // -- 3. graph PDC: parallel paths through a latent bus stay aligned --------
    {
        RenderRig rig(512);
        auto impulse = std::make_shared<juce::AudioBuffer<float>>(1, 4096);
        impulse->clear();
        impulse->setSample(0, 100, 1.0f);
        rig.cache.put("imp", std::move(impulse));
        DelayProc latent(64);

        ProjectModel m;
        TrackModel a; a.id = "a"; a.ord = 1; a.output = "bus1"; // through latent bus
        ClipModel ca; ca.id = "ca"; ca.assetRef = "imp"; ca.start = 0; ca.length = 4096;
        a.clips.push_back(ca);
        TrackModel b; b.id = "b"; b.ord = 2; // direct to master
        ClipModel cb = ca; cb.id = "cb";
        b.clips.push_back(cb);
        TrackModel bus; bus.id = "bus1"; bus.ord = 1; bus.kind = TrackKind::Bus;
        PluginSlotModel slot; slot.id = "lat"; slot.ord = 1;
        bus.chain.push_back(slot);
        m.tracks.push_back(a);
        m.tracks.push_back(b);
        m.tracks.push_back(bus);

        rig.compiler.resolveProcessor = [&](const std::string& id) -> RtProcessor* {
            return id == "lat" ? &latent : nullptr;
        };
        rig.compiler.resolveLatency = [&](const std::string& id) {
            return id == "lat" ? 64 : 0;
        };
        rig.compiler.compileAndPublish(m);
        check(rig.compiler.lastMaxChainLatency() == 64, "graph PDC reports the deep path");

        rig.engine.transport().playing = true;
        rig.engine.transport().seek(0);
        rig.render(512);
        // both impulses should land at 100 + 64 (uniform shift), summed to 2x
        int peak = 0;
        for (int i = 1; i < 512; ++i)
            if (std::abs(rig.left[i]) > std::abs(rig.left[peak])) peak = i;
        check(peak == 164, "direct track delayed to align with the latent bus path",
              "peak@" + std::to_string(peak));
        check(std::abs(rig.left[164] - 2.0f) < 1e-3f,
              "aligned impulses sum coherently (no comb, no smear)",
              "amp=" + std::to_string(rig.left[164]));
        rig.exchange.rtStopped();
    }

    // -- 4. defensive routing: self/unknown/backward targets fall back to master
    {
        RenderRig rig(256);
        rig.cache.put("assetA", constantBuffer(1, 48000, 0.5f));
        ProjectModel m;
        TrackModel t; t.id = "t1"; t.ord = 1; t.output = "nonexistent";
        ClipModel c; c.id = "c1"; c.assetRef = "assetA"; c.start = 0; c.length = 48000;
        t.clips.push_back(c);
        TrackModel bus; bus.id = "bus1"; bus.ord = 1; bus.kind = TrackKind::Bus;
        bus.output = "bus1"; // self-loop
        m.tracks.push_back(t);
        m.tracks.push_back(bus);
        rig.compiler.compileAndPublish(m);
        rig.engine.transport().playing = true;
        rig.engine.transport().seek(0);
        rig.render(256);
        check(std::abs(rig.left[0] - 0.5f) < 1e-5f,
              "unknown + self-loop targets fall back to master (audible, no cycle)");
        rig.exchange.rtStopped();
    }
}

static void testMidiEngine()
{
    section("10. U5 MIDI engine: note events, offsets, discontinuity flush");

    struct CaptureInstrument : RtProcessor
    {
        std::vector<RtMidiEvent> seen;
        int blocks = 0;
        void process(float* const*, int, int) noexcept override { ++blocks; }
        void processMidi(float* const* ch, int n, int ns,
                         const RtMidiEvent* ev, int numEv) override
        {
            for (int i = 0; i < numEv; ++i) seen.push_back(ev[i]);
            process(ch, n, ns);
        }
    };
    CaptureInstrument inst;

    RenderRig rig(256);
    ProjectModel m;
    TrackModel t; t.id = "inst"; t.ord = 1; t.kind = TrackKind::Instrument;
    ClipModel c; c.id = "mc"; c.isMidi = true; c.start = 1000; c.length = 4000;
    c.notes.push_back({ "n1", 60, 0, 500, 100 });     // timeline 1000..1500
    c.notes.push_back({ "n2", 64, 3900, 500, 90 });   // clipped at clip end 5000
    t.clips.push_back(c);
    PluginSlotModel slot; slot.id = "synth"; slot.ord = 1;
    t.chain.push_back(slot);
    m.tracks.push_back(t);

    rig.compiler.resolveProcessor = [&](const std::string& id) -> RtProcessor* {
        return id == "synth" ? &inst : nullptr;
    };
    rig.compiler.compileAndPublish(m);
    rig.engine.transport().playing = true;
    rig.engine.transport().seek(896); // note-on lands at offset 104 in block 1

    rig.render(256); // 896..1152: expect all-notes-off (seek disc.) + n1 on
    bool sawFlush = false, sawOn = false;
    int onOffset = -1;
    for (const auto& ev : inst.seen)
    {
        if (ev.status == 0xB0 && ev.data1 == 123) sawFlush = true;
        if (ev.status == 0x90 && ev.data1 == 60) { sawOn = true; onOffset = ev.sampleOffset; }
    }
    check(sawFlush, "seek discontinuity emits all-notes-off first");
    check(sawOn && onOffset == 104, "note-on lands at the exact sample offset",
          "offset=" + std::to_string(onOffset));

    inst.seen.clear();
    rig.render(256); // 1152..1408: contiguous, no flush; n1 off at 1500? no (next)
    for (const auto& ev : inst.seen)
        check(!(ev.status == 0xB0 && ev.data1 == 123), "contiguous blocks don't flush");
    inst.seen.clear();
    rig.render(256); // 1408..1664: n1 off at 1500 -> offset 92
    bool sawOff = false;
    int offOffset = -1;
    for (const auto& ev : inst.seen)
        if (ev.status == 0x80 && ev.data1 == 60) { sawOff = true; offOffset = ev.sampleOffset; }
    check(sawOff && offOffset == 92, "note-off at note end, exact offset",
          "offset=" + std::to_string(offOffset));

    // note clipped by clip end: off must fire at clip end (5000), not 3900+500=...
    // n2: starts 4900 (timeline), ends min(4900+500, 5000)=5000
    inst.seen.clear();
    rig.engine.transport().seek(4864);
    rig.render(256); // 4864..5120: flush + n2 on @36, off @136
    int on2 = -1, off2 = -1;
    for (const auto& ev : inst.seen)
    {
        if (ev.status == 0x90 && ev.data1 == 64) on2 = ev.sampleOffset;
        if (ev.status == 0x80 && ev.data1 == 64) off2 = ev.sampleOffset;
    }
    check(on2 == 36 && off2 == 136, "note windowed to the clip boundary",
          "on=" + std::to_string(on2) + " off=" + std::to_string(off2));
    check(inst.blocks > 0, "instrument runs every block (tails keep ringing)");
    rig.exchange.rtStopped();
}

int main()
{
    std::printf("P1 engine core tests\n");
    testRenderCorrectness();
    testTransportAndLoop();
    testRtSafety();
    testPublishStormReclamation();
    testPeakCache();
    testMuteSolo();
    testMetering();
    testRoutingGraph();
    testMidiEngine();
    testPerTrackMonitor();
    std::printf("\n%s\n", failures == 0 ? "ALL CHECKS PASSED" : "SOME CHECKS FAILED");
    return failures == 0 ? 0 : 1;
}
