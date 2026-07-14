// Wires the whole P1 walking skeleton together for the UI:
// ProjectDoc (CRDT) <-> SyncSession (C2) on one side, Compiler -> Snapshot
// -> Engine -> audio device on the other. Message thread owns everything
// except Engine::render, which the audio thread reaches through the
// SnapshotExchange only.
#pragma once

#include "../crdt/ProjectDoc.h"
#include "../crdt/UndoEngine.h"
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
    std::function<void(juce::String)> onToast; // non-blocking notice (lock denials etc.)

    explicit AppState(const juce::String& userId)
        : project(userId.toStdString()), session(project)
    {
        session.onRemoteChange = [this] {
            resolveAssets();
            recompile();
        };
        session.onPresenceChange = [this] { notify(); };
        session.onLocksChanged = [this] { checkStagedGrants(); notify(); };
        session.onLockDenied = [this](const std::string& objectId, const std::string& holder) {
            handleLockDenied(objectId, holder);
        };
        session.onConnected = [this] { reconcileStagedEdits(); };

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
        undo.record(project.addClip(trackId,
                        "c-" + juce::Uuid().toDashedString().substring(0, 8).toStdString(),
                        ref, start, src->getNumSamples()));
        localEdited();
    }

    // ---- clip gestures: implicit lock on start, heartbeat, release on end ---

    /** Returns false (with a toast) when a peer holds the clip's lock. */
    bool beginClipGesture(const std::string& trackId, const std::string& clipId)
    {
        if (session.isLockedByPeer(clipId))
        {
            toast("locked by " + session.locks().at(clipId));
            return false;
        }
        gestureTrack_ = trackId;
        gestureClip_ = clipId;
        undo.beginGesture();
        if (session.isConnected())
            session.sendLock("acquire", clipId);
        lastLockRenew_ = juce::Time::getMillisecondCounter();
        return true;
    }

    void endClipGesture()
    {
        if (gestureClip_.empty()) return;
        const auto sealed = undo.endGesture();
        if (session.isConnected())
            session.sendLock("release", gestureClip_);
        else if (!sealed.empty())
            stageOffline(gestureClip_, sealed); // reconcile on reconnect (C2)
        gestureClip_.clear();
        gestureTrack_.clear();
    }

    void moveClip(const std::string& trackId, const std::string& clipId, int64_t newStart)
    {
        undo.record(project.setClipField(trackId, clipId, "start", std::max<int64_t>(0, newStart)));
        localEdited();
    }

    void removeClip(const std::string& trackId, const std::string& clipId)
    {
        if (session.isLockedByPeer(clipId)) { toast("locked by " + session.locks().at(clipId)); return; }
        undo.record(project.removeClip(trackId, clipId));
        localEdited();
    }

    void splitClipAt(const std::string& trackId, const std::string& clipId, int64_t at)
    {
        if (session.isLockedByPeer(clipId)) { toast("locked by " + session.locks().at(clipId)); return; }
        undo.record(project.splitClip(trackId, clipId, at));
        localEdited();
    }

    void performUndo()
    {
        report(undo.undo(), "undo");
        localEdited();
    }
    void performRedo()
    {
        report(undo.redo(), "redo");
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
    crdt::UndoEngine undo { project };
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

    void toast(const std::string& msg)
    {
        if (onToast) onToast(juce::String(msg));
    }

    void report(const crdt::UndoReport& r, const char* what)
    {
        if (!r.skippedFields.empty() || !r.skippedStructural.empty())
            toast(std::string(what) + ": " + std::to_string(r.skippedFields.size()
                  + r.skippedStructural.size()) + " item(s) changed by a peer, skipped");
    }

    // ---- lock lifecycle -------------------------------------------------------

    void handleLockDenied(const std::string& objectId, const std::string& holder)
    {
        if (objectId == gestureClip_)
        {
            // gesture raced a peer's acquire: roll back and cancel the drag
            undo.cancelGesture();
            gestureClip_.clear();
            gestureTrack_.clear();
            session.flushLocal();
            recompile();
            toast("clip locked by " + holder + " — edit cancelled");
            return;
        }
        // reconnect staging: our offline edit lost to the current holder
        if (const auto it = staged_.find(objectId); it != staged_.end())
        {
            undo.applyInverseOf(it->second);
            staged_.erase(it);
            session.flushLocal();
            recompile();
            toast("offline edit to a clip now locked by " + holder + " was rolled back");
        }
    }

    void stageOffline(const std::string& clipId, const crdt::EditRecord& rec)
    {
        auto& acc = staged_[clipId];
        acc.label = rec.label;
        acc.fields.insert(acc.fields.end(), rec.fields.begin(), rec.fields.end());
        acc.added.insert(acc.added.end(), rec.added.begin(), rec.added.end());
        acc.removed.insert(acc.removed.end(), rec.removed.begin(), rec.removed.end());
    }

    /** On reconnect: apply-if-free — try to acquire every staged object's
        lock. Grant = our edit stands (release + unstage); denial = rollback
        (handleLockDenied). The CRDT ops themselves already synced in the
        welcome push; "staged" governs whether they survive. */
    void reconcileStagedEdits()
    {
        for (const auto& [objectId, rec] : staged_)
            session.sendLock("acquire", objectId);
    }

    void checkStagedGrants()
    {
        for (auto it = staged_.begin(); it != staged_.end();)
        {
            const auto lock = session.locks().find(it->first);
            if (lock != session.locks().end() && lock->second == project.userId())
            {
                session.sendLock("release", it->first); // edit stands
                it = staged_.erase(it);
            }
            else ++it;
        }
    }

    void timerCallback() override
    {
        session.poll();
        session.flushLocal(); // catch any mutation path that forgot to flush

        // drag-gesture heartbeat: renew well inside the 60 s lease TTL
        if (!gestureClip_.empty() && session.isConnected())
        {
            const auto now = juce::Time::getMillisecondCounter();
            if (now - lastLockRenew_ > 15000)
            {
                session.sendLock("renew", gestureClip_);
                lastLockRenew_ = now;
            }
        }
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
    std::string gestureTrack_, gestureClip_;
    uint32_t lastLockRenew_ = 0;
    std::map<std::string, crdt::EditRecord> staged_; // offline edits awaiting locks
};

} // namespace daw::app
