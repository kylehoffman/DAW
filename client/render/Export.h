// §6 export on the offline render engine: master bounce to .wav
// (16/24/32-bit float) or .m4a (AAC via macOS afconvert — audio-only per
// PLAN), and per-track stem export. All client-side; missing-plugin
// segments resolve through §5.3 stem substitution in the compiler, so any
// project member can produce the full correct mixdown.
#pragma once

#include "StemRender.h"

namespace daw::render
{

struct ExportResult
{
    bool ok = false;
    juce::File file;
    int64_t lengthSamples = 0;
    juce::String error;
};

enum class ExportFormat { Wav16, Wav24, Wav32f, M4a };

inline int64_t projectEndSample(const daw::engine::ProjectModel& model)
{
    int64_t end = 0;
    for (const auto& t : model.tracks)
    {
        end = std::max(end, trackEndSample(t));
        if (!t.freeze.stemRef.empty())
            end = std::max(end, t.freeze.stemStart + t.freeze.stemLength);
    }
    return end;
}

/** Master bounce of [0, projectEnd + tailPad). The renderer must be given
    resolvers/policy identical to live playback (no forked DSP paths). */
inline ExportResult exportMaster(daw::engine::OfflineRenderer& renderer,
                                 const daw::engine::ProjectModel& model,
                                 const juce::File& outFile, ExportFormat format,
                                 int64_t tailPadSamples = 48000)
{
    ExportResult result;
    result.file = outFile;
    const int64_t length = projectEndSample(model) + tailPadSamples;
    if (length <= tailPadSamples) { result.error = "empty project"; return result; }
    result.lengthSamples = length;

    if (format != ExportFormat::M4a)
    {
        const int depth = format == ExportFormat::Wav16 ? 16
                        : format == ExportFormat::Wav24 ? 24 : 0; // 0 = 32f
        const auto r = renderer.renderToWav(model, 0, length, outFile, depth);
        result.ok = r.ok;
        result.error = r.error;
        return result;
    }

    // m4a: render a 32f WAV, then AAC-encode with the OS encoder
    const juce::File tmpWav = outFile.getSiblingFile(".export-tmp.wav");
    const auto r = renderer.renderToWav(model, 0, length, tmpWav, 0);
    if (!r.ok) { result.error = r.error; return result; }

    outFile.deleteFile();
    juce::ChildProcess afconvert;
    // StringArray overload: ChildProcess::start(String) tokenizes on spaces
    // without honoring quotes, which mangles paths
    const juce::StringArray cmd { "afconvert", "-f", "m4af", "-d", "aac", "-b", "256000",
                                  tmpWav.getFullPathName(), outFile.getFullPathName() };
    if (afconvert.start(cmd) && afconvert.waitForProcessToFinish(60000)
        && afconvert.getExitCode() == 0 && outFile.existsAsFile())
        result.ok = true;
    else
        result.error = "afconvert failed: " + afconvert.readAllProcessOutput();
    tmpWav.deleteFile();
    return result;
}

/** Per-track stems into `outDir` (24-bit WAV, mixer applied — a stem export
    is "the track as heard", unlike §5.3 substitution stems which are
    pre-mixer). Returns one result per track, same order as the model. */
inline std::vector<ExportResult> exportStems(daw::engine::OfflineRenderer& renderer,
                                             const daw::engine::ProjectModel& model,
                                             const juce::File& outDir,
                                             int64_t tailPadSamples = 48000)
{
    std::vector<ExportResult> results;
    outDir.createDirectory();
    const int64_t length = projectEndSample(model) + tailPadSamples;
    for (const auto& t : model.tracks)
    {
        daw::engine::ProjectModel solo = model;
        solo.tracks.clear();
        for (const auto& other : model.tracks)
            if (other.id == t.id) solo.tracks.push_back(other);

        ExportResult r;
        r.file = outDir.getChildFile(juce::String(t.name.empty() ? t.id : t.name)
                                         .replaceCharacters("/\\:", "---") + ".wav");
        r.lengthSamples = length;
        const auto rr = renderer.renderToWav(solo, 0, length, r.file, 24);
        r.ok = rr.ok;
        r.error = rr.error;
        results.push_back(std::move(r));
    }
    return results;
}

} // namespace daw::render
