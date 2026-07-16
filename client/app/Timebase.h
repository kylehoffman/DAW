// U1 timebase: the one place samples become musical time (bars/beats) and
// pixels, and the one place snapping happens. Single tempo + 4/4-style
// fixed signature for now (tempo-change markers are out of scope); tempo
// and time signature come from project settings.
//
// Conventions implemented (DAWdesign.md §3):
//  - zoom-adaptive grid: pick the finest musical division whose spacing is
//    at least kMinGridPx on screen (bar multiples when zoomed way out)
//  - snap: nearest grid line; callers pass `bypass` (Alt held) through
#pragma once

#include <juce_core/juce_core.h>
#include <cmath>
#include <cstdint>
#include <vector>

namespace daw::app
{

class Timebase
{
public:
    static constexpr double kMinGridPx = 14.0; // finest visible/snappable spacing

    double sampleRate = 48000.0;
    double tempoBpm = 120.0;
    int beatsPerBar = 4;

    // zoom state (samples per horizontal pixel)
    double samplesPerPixel = 1200.0;
    static constexpr double kMinSpp = 8.0;      // ~6 ms/px, plenty for editing
    static constexpr double kMaxSpp = 48000.0;  // 1 s/px, whole-song views

    // ---- conversions -----------------------------------------------------------

    double samplesPerBeat() const { return sampleRate * 60.0 / juce::jmax(1.0, tempoBpm); }
    double samplesPerBar() const { return samplesPerBeat() * beatsPerBar; }

    double samplesToBeats(int64_t samples) const { return (double) samples / samplesPerBeat(); }
    int64_t beatsToSamples(double beats) const
    {
        return (int64_t) std::llround(beats * samplesPerBeat());
    }

    /** 1-based bars.beats display, e.g. "3.2" = bar 3, beat 2. */
    juce::String barsBeatsText(int64_t samples) const
    {
        const double beats = samplesToBeats(std::max<int64_t>(0, samples));
        const int bar = (int) (beats / beatsPerBar) + 1;
        const int beat = (int) std::fmod(beats, (double) beatsPerBar) + 1;
        return juce::String(bar) + "." + juce::String(beat);
    }

    juce::String minSecText(int64_t samples) const
    {
        const double s = (double) samples / sampleRate;
        const int min = (int) (s / 60.0);
        return juce::String(min) + ":" + juce::String(s - min * 60.0, 2).paddedLeft('0', 5);
    }

    // ---- pixels ---------------------------------------------------------------

    int64_t xToSample(double x) const
    {
        return (int64_t) std::llround(std::max(0.0, x) * samplesPerPixel);
    }
    double sampleToX(int64_t sample) const { return (double) sample / samplesPerPixel; }

    /** Zoom about a fixed timeline sample so the point under the cursor
        stays put. Returns the new scroll origin (samples at x=0). */
    int64_t zoomAbout(double factor, int64_t sampleAtPointer, double pointerX)
    {
        samplesPerPixel = juce::jlimit(kMinSpp, kMaxSpp, samplesPerPixel * factor);
        return std::max<int64_t>(0,
            sampleAtPointer - (int64_t) std::llround(pointerX * samplesPerPixel));
    }

    // ---- grid + snap (zoom-adaptive) --------------------------------------------

    /** Grid step in samples: the finest power-of-two beat division (or bar
        multiple when zoomed out) that renders at >= kMinGridPx. */
    int64_t gridStepSamples() const
    {
        double step = samplesPerBeat();
        // subdivide down to 1/32 beats while it stays readable
        for (int i = 0; i < 5 && (step / 2.0) / samplesPerPixel >= kMinGridPx; ++i)
            step /= 2.0;
        // coarsen to bars, then multiples of bars, while too dense
        if (step / samplesPerPixel < kMinGridPx)
        {
            step = samplesPerBar();
            while (step / samplesPerPixel < kMinGridPx) step *= 2.0;
        }
        return std::max<int64_t>(1, (int64_t) std::llround(step));
    }

    /** True when the grid line at `sample` starts a bar (for heavier ruler
        ticks / labels). */
    bool isBarLine(int64_t sample) const
    {
        const double bars = (double) sample / samplesPerBar();
        return std::abs(bars - std::round(bars)) * samplesPerBar() < 1.0;
    }

    /** Snap to the nearest grid line (plus optional extra targets — other
        clips' edges). `bypass` = Alt held: no snapping (universal). */
    int64_t snap(int64_t sample, bool bypass = false,
                 const std::vector<int64_t>& extraTargets = {}) const
    {
        if (bypass) return std::max<int64_t>(0, sample);
        const int64_t step = gridStepSamples();
        int64_t best = (int64_t) std::llround((double) sample / (double) step) * step;
        int64_t bestDist = std::abs(best - sample);

        // clip-edge magnetism within half a grid step
        for (const int64_t t : extraTargets)
            if (std::abs(t - sample) < bestDist && std::abs(t - sample) <= step / 2)
            {
                best = t;
                bestDist = std::abs(t - sample);
            }
        return std::max<int64_t>(0, best);
    }

    bool snapEnabled = true; // Cmd+4 toggles; Alt bypasses per-gesture
};

} // namespace daw::app
