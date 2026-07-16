// U1a: timebase math — conversions, zoom-adaptive grid, snapping.
#include "../app/Timebase.h"
#include <cstdio>

using daw::app::Timebase;

static int failures = 0;
static void check(bool cond, const char* label, const std::string& detail = {})
{
    if (!cond) ++failures;
    std::printf("  [%s] %s%s%s\n", cond ? "PASS" : "FAIL", label,
                detail.empty() ? "" : " — ", detail.c_str());
}

int main()
{
    std::printf("U1 timebase tests\n");
    Timebase tb;
    tb.sampleRate = 48000.0;
    tb.tempoBpm = 120.0; // 1 beat = 24000 samples, 1 bar = 96000
    tb.beatsPerBar = 4;

    // conversions
    check(tb.samplesPerBeat() == 24000.0, "samples per beat at 120 BPM / 48k");
    check(tb.beatsToSamples(4.0) == 96000, "4 beats = 1 bar = 96000 samples");
    check(tb.samplesToBeats(48000) == 2.0, "48000 samples = 2 beats");
    check(tb.barsBeatsText(0) == "1.1", "position 0 shows 1.1",
          tb.barsBeatsText(0).toStdString());
    check(tb.barsBeatsText(96000) == "2.1", "bar boundary shows 2.1");
    check(tb.barsBeatsText(96000 + 24000) == "2.2", "bar 2 beat 2");
    check(tb.minSecText(72000) == "0:01.50", "min:sec formatting",
          tb.minSecText(72000).toStdString());

    // grid adapts to zoom: fine when zoomed in, bars+ when zoomed out
    tb.samplesPerPixel = 50.0; // very zoomed in
    const int64_t fine = tb.gridStepSamples();
    check(fine <= 24000 / 4 && (double) fine / tb.samplesPerPixel >= Timebase::kMinGridPx,
          "zoomed in: sub-beat grid, still readable",
          "step=" + std::to_string(fine));
    tb.samplesPerPixel = 20000.0; // zoomed way out
    const int64_t coarse = tb.gridStepSamples();
    check(coarse >= 96000 && (double) coarse / tb.samplesPerPixel >= Timebase::kMinGridPx,
          "zoomed out: bar-multiple grid",
          "step=" + std::to_string(coarse));
    check(coarse % 96000 == 0, "coarse grid stays on bar boundaries");

    // bar-line detection
    check(tb.isBarLine(0) && tb.isBarLine(96000) && !tb.isBarLine(24000),
          "bar lines detected, beats are not bars");

    // snapping
    tb.samplesPerPixel = 200.0;
    const int64_t step = tb.gridStepSamples();
    check(tb.snap(step + step / 3) == step, "snaps down to nearest line");
    check(tb.snap(step + (2 * step) / 3) == 2 * step, "snaps up to nearest line");
    check(tb.snap(12345, /*bypass*/ true) == 12345, "Alt bypass returns raw position");
    check(tb.snap(-500) == 0, "snap clamps at 0");

    // clip-edge magnetism beats the grid when closer
    const int64_t edge = step + step / 10;
    check(tb.snap(step + step / 8, false, { edge }) == edge,
          "clip-edge target wins when nearer than the grid line");
    check(tb.snap(step * 5, false, { edge }) == step * 5,
          "far-away edge target is ignored");

    // zoomAbout keeps the pointed-at sample under the pointer
    tb.samplesPerPixel = 1000.0;
    const int64_t pointedSample = 480000;
    const double pointerX = 300.0;
    const int64_t newOrigin = tb.zoomAbout(0.5, pointedSample, pointerX);
    const int64_t sampleUnderPointer = newOrigin + (int64_t) (pointerX * tb.samplesPerPixel);
    check(std::abs(sampleUnderPointer - pointedSample) <= (int64_t) tb.samplesPerPixel,
          "zoomAbout keeps the sample under the cursor",
          "delta=" + std::to_string(sampleUnderPointer - pointedSample));
    check(tb.samplesPerPixel == 500.0, "zoom factor applied");

    // zoom clamps
    tb.zoomAbout(1e-9, 0, 0);
    check(tb.samplesPerPixel == Timebase::kMinSpp, "zoom-in clamps");
    tb.zoomAbout(1e9, 0, 0);
    check(tb.samplesPerPixel == Timebase::kMaxSpp, "zoom-out clamps");

    std::printf("\n%s\n", failures == 0 ? "ALL CHECKS PASSED" : "SOME CHECKS FAILED");
    return failures == 0 ? 0 : 1;
}
