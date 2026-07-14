// Wires the whole P1 walking skeleton together for the UI:
// ProjectDoc (CRDT) <-> SyncSession (C2) on one side, Compiler -> Snapshot
// -> Engine -> audio device on the other. Message thread owns everything
// except Engine::render, which the audio thread reaches through the
// SnapshotExchange only.
#pragma once

#include "../crdt/ProjectDoc.h"
#include "../net/SyncSession.h"
#include "../engine/Compiler.h"
#include "../engine/Engine.h"
#include <juce_audio_devices/juce_audio_devices.h>

namespace daw::app
{

class AppState : private juce::AudioIODeviceCallback,
                 private juce::Timer
{
public:
    std::function<void()> onModelChanged; // UI repaint hook (message thread)

    explicit AppState(const juce::String& userId)
        : project(userId.toStdString()), session(project)
    {
        session.onRemoteChange = [this] {
            resolveAssets();
            recompile();
        };
        session.onPresenceChange = [this] { notify(); };

        deviceManager.initialiseWithDefaultDevices(0, 2);
        deviceManager.addAudioCallback(this);
        startTimerHz(30); // poll socket + flush local ops
    }

    ~AppState() override
    {
        stopTimer();
        deviceManager.removeAudioCallback(this);
        session.disconnect();
    }

    bool connect(const juce::String& host, int port, const juce::String& projectId)
    {
        return session.connect(host, port, projectId, "dev");
    }

    // ---- gestures (all end with: mutate CRDT, sync, recompile) -------------
    void addTrack(const juce::String& name)
    {
        project.initProjectIfEmpty(sampleRate());
        double maxOrd = 0;
        for (const auto& t : model.tracks) maxOrd = std::max(maxOrd, t.ord);
        project.addTrack("t-" + juce::Uuid().toDashedString().substring(0, 8).toStdString(),
                         name.toStdString(), maxOrd + 1);
        localEdited();
    }

    void addClipFromFile(const std::string& trackId, const juce::File& file, int64_t start)
    {
        const std::string ref = "file:" + file.getFullPathName().toStdString();
        const auto src = cache.load(ref, file);
        if (src == nullptr) return;
        project.addClip(trackId, "c-" + juce::Uuid().toDashedString().substring(0, 8).toStdString(),
                        ref, start, src->getNumSamples());
        localEdited();
    }

    void moveClip(const std::string& trackId, const std::string& clipId, int64_t newStart)
    {
        project.setClipField(trackId, clipId, "start", std::max<int64_t>(0, newStart));
        localEdited();
    }

    void removeClip(const std::string& trackId, const std::string& clipId)
    {
        project.removeClip(trackId, clipId);
        localEdited();
    }

    void sendCursor(const std::string& trackId, int64_t sample)
    {
        auto* cursor = new juce::DynamicObject();
        cursor->setProperty("trackId", juce::String(trackId));
        cursor->setProperty("tick", (double) sample);
        auto* msg = new juce::DynamicObject();
        msg->setProperty("cursor", juce::var(cursor));
        session.sendPresence(juce::var(msg));
    }

    double sampleRate() const { return currentSampleRate_; }

    // ---- shared state the UI reads ------------------------------------------
    crdt::ProjectDoc project;
    net::SyncSession session;
    engine::ProjectModel model; // last compiled model (paint source)
    engine::SampleCache cache;
    engine::SnapshotExchange exchange;
    engine::Engine engine { exchange };
    engine::Compiler compiler { cache, exchange };
    juce::AudioDeviceManager deviceManager;

private:
    void localEdited()
    {
        session.flushLocal();
        recompile();
    }

    void recompile()
    {
        model = project.toModel();
        compiler.compileAndPublish(model);
        notify();
    }

    /** Load any file:-referenced assets that appeared via remote ops and are
        present on this machine; unsynced ones stay placeholders (silent). */
    void resolveAssets()
    {
        for (const auto& t : project.toModel().tracks)
            for (const auto& c : t.clips)
                if (c.assetRef.rfind("file:", 0) == 0 && cache.get(c.assetRef) == nullptr)
                    cache.load(c.assetRef, juce::File(juce::String(c.assetRef.substr(5))));
    }

    void notify()
    {
        if (onModelChanged) onModelChanged();
    }

    void timerCallback() override
    {
        session.poll();
        session.flushLocal(); // catch any mutation path that forgot to flush
    }

    // ---- audio thread --------------------------------------------------------
    void audioDeviceIOCallbackWithContext(const float* const*, int,
                                          float* const* outputs, int numOutputs,
                                          int numSamples,
                                          const juce::AudioIODeviceCallbackContext&) override
    {
        engine.render(outputs, numOutputs, numSamples);
    }

    void audioDeviceAboutToStart(juce::AudioIODevice* device) override
    {
        currentSampleRate_ = device->getCurrentSampleRate();
    }

    void audioDeviceStopped() override { exchange.rtStopped(); }

    double currentSampleRate_ = 48000.0;
};

} // namespace daw::app
