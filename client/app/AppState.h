// Wires the whole P1 walking skeleton together for the UI:
// ProjectDoc (CRDT) <-> SyncSession (C2) on one side, Compiler -> Snapshot
// -> Engine -> audio device on the other. Message thread owns everything
// except Engine::render, which the audio thread reaches through the
// SnapshotExchange only.
#pragma once

#include "SystemConfig.h"
#include "PluginRuntime.h"
#include "../crdt/ProjectDoc.h"
#include "../crdt/UndoEngine.h"
#include "../net/SyncSession.h"
#include "../net/TransferManager.h"
#include "../engine/Compiler.h"
#include "../engine/Engine.h"
#include "../engine/Recorder.h"
#include "../render/StemService.h"
#include <juce_audio_devices/juce_audio_devices.h>
#include <set>
#include <thread>

namespace daw::app
{

class AppState : private juce::AudioIODeviceCallback,
                 private juce::Timer
{
public:
    std::function<void()> onModelChanged; // UI repaint hook (message thread)
    std::function<void(juce::String)> onToast; // non-blocking notice (lock denials etc.)

    explicit AppState(const juce::String& userId)
        : project(userId.toStdString()), session(project),
          catalog(findTool("plugin_scanner"),
                  juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory)
                      .getChildFile("DAW/plugin-catalog.json")),
          plugins(catalog, findTool("plugin_host"))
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
        session.onSaved = [this](juce::var meta) {
            toast(("saved: " + meta.getProperty("name", "?").toString() + " (by "
                   + meta.getProperty("author", "?").toString() + ")").toStdString());
        };

        // §7.3 polish: undo never forces through a peer's lock
        undo.lockHolder = [this](const std::string& objectId) -> std::string {
            const auto it = session.locks().find(objectId);
            return it != session.locks().end() && it->second != project.userId()
                ? it->second : std::string();
        };

        // chains resolve to live sandbox proxies (P4)
        compiler.resolveProcessor = [this](const std::string& slotId) -> engine::RtProcessor* {
            return plugins.proxy(slotId);
        };
        compiler.resolveLatency = [this](const std::string& slotId) {
            auto* p = plugins.proxy(slotId);
            return p != nullptr ? p->latencySamples() : 0;
        };
        plugins.onProxiesChanged = [this] { recompile(); };

        // §4.4 per-track LIVE monitor (local-only, never synced)
        compiler.isMonitored = [this](const engine::TrackModel& t) {
            return t.id == monitoredTrack_;
        };

        deviceManager.initialiseWithDefaultDevices(2, 2); // inputs for recording (P3)
        if (config.bufferSize() > 0) applyBufferSize(config.bufferSize());
        deviceManager.addAudioCallback(this);
        startTimerHz(30); // poll socket + flush local ops
    }

    ~AppState() override
    {
        stopTimer();
        deviceManager.removeAudioCallback(this);
        plugins.shutdownAll();
        session.disconnect();
    }

    /** Dev-tree tool discovery: sibling of the .app bundle's build dir. */
    static juce::File findTool(const juce::String& name)
    {
        const auto exe = juce::File::getSpecialLocation(juce::File::currentExecutableFile);
        for (auto dir = exe.getParentDirectory(); dir.getParentDirectory() != dir;
             dir = dir.getParentDirectory())
        {
            const auto candidate = dir.getChildFile(name + "_artefacts/Release/" + name);
            if (candidate.existsAsFile()) return candidate;
        }
        return exe.getSiblingFile(name); // packaged layout: tools beside the app
    }

    bool connect(const juce::String& host, int port, const juce::String& projectId)
    {
        // C3 asset store lives at sync port + 1 (server.ts CLI convention)
        transfers = std::make_unique<net::TransferManager>(
            "http://" + host + ":" + juce::String(port + 1),
            config.assetCacheDir());
        stems = std::make_unique<render::StemService>(project, cache, *transfers,
                                                      findTool("plugin_host"));
        stems->onStemPublished = [this] {
            juce::MessageManager::callAsync([this] { session.flushLocal(); recompile(); });
        };
        return session.connect(host, port, projectId, "dev");
    }

    // ---- gestures (all end with: mutate CRDT, sync, recompile) -------------
    void addTrack(const juce::String& name)
    {
        project.initProjectIfEmpty(sampleRate());
        // §8 soft cap: warn above the project's threshold, never hard-block
        const int cap = (int) (double) project.settingsVar().getProperty("trackSoftCap", 64.0);
        if ((int) model.tracks.size() + 1 > cap)
            toast("over the project's soft track cap (" + std::to_string(cap)
                  + ") — added anyway; collaborators on weaker machines may struggle");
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

    // ---- track selection (local UI state; record + chain panel target) -------

    const std::string& selectedTrack() const { return selectedTrack_; }
    void selectTrack(const std::string& trackId)
    {
        selectedTrack_ = trackId;
        notify();
    }

    /** Delete a whole track (undoable; refused while a peer holds any of
        its clips). */
    void removeTrack(const std::string& trackId)
    {
        for (const auto& t : model.tracks)
            if (t.id == trackId)
                for (const auto& c : t.clips)
                    if (session.isLockedByPeer(c.id))
                    {
                        toast("can't delete: clip locked by " + session.locks().at(c.id));
                        return;
                    }
        if (selectedTrack_ == trackId) selectedTrack_.clear();
        if (monitoredTrack_ == trackId) monitoredTrack_.clear();
        armed_.erase(trackId);
        undo.record(project.removeTrack(trackId));
        localEdited();
    }

    // ---- clip selection (U1: shortcut target) --------------------------------

    struct ClipRef { std::string trackId, clipId; bool valid() const { return !clipId.empty(); } };
    const ClipRef& selectedClip() const { return selectedClip_; }
    void selectClip(const std::string& trackId, const std::string& clipId)
    {
        selectedClip_ = { trackId, clipId };
        notify();
    }
    void clearClipSelection() { selectedClip_ = {}; notify(); }

    /** The selected clip's model, or nullptr if it vanished (peer delete). */
    const engine::ClipModel* selectedClipModel() const
    {
        for (const auto& t : model.tracks)
            if (t.id == selectedClip_.trackId)
                for (const auto& c : t.clips)
                    if (c.id == selectedClip_.clipId) return &c;
        return nullptr;
    }

    // ---- loop region (U1: shared project state; engine wraps on it) ----------

    void setLoop(int64_t start, int64_t end, bool enabled)
    {
        project.setSetting("loopStart", (double) std::max<int64_t>(0, start));
        project.setSetting("loopEnd", (double) std::max(end, start));
        project.setSetting("loopEnabled", enabled ? 1.0 : 0.0);
        localEdited();
    }
    void toggleLoop() { setLoop(model.loopStart, model.loopEnd, !model.loopEnabled); }

    double tempoBpm() const
    {
        return (double) project.settingsVar().getProperty("tempo", 120.0);
    }

    // ---- clip shortcut ops (U1) ------------------------------------------------

    void cutClip(const std::string& trackId, const std::string& clipId)
    {
        if (session.isLockedByPeer(clipId)) { toast("locked by " + session.locks().at(clipId)); return; }
        copyClip(trackId, clipId);
        undo.record(project.removeClip(trackId, clipId));
        if (selectedClip_.clipId == clipId) selectedClip_ = {};
        localEdited();
    }

    /** Cmd+D: clone directly after itself (standard duplicate). */
    void duplicateClip(const std::string& trackId, const std::string& clipId)
    {
        const auto src = project.clipVar(trackId, clipId);
        if (!src.isObject()) return;
        juce::var clip = src.clone();
        const auto newStart = (double) src.getProperty("start", 0.0)
                              + (double) src.getProperty("length", 0.0);
        clip.getDynamicObject()->setProperty(
            "id", "c-" + juce::Uuid().toDashedString().substring(0, 8));
        clip.getDynamicObject()->setProperty("start", newStart);
        project.insertClipVar(trackId, clip);
        crdt::EditRecord rec { "duplicate clip" };
        rec.added.push_back({ trackId, clip });
        undo.record(std::move(rec));
        selectClip(trackId, clip.getProperty("id", "").toString().toStdString());
        localEdited();
    }

    /** Cmd+E: split the selected clip at the playhead. */
    void splitSelectedAtPlayhead()
    {
        if (const auto* c = selectedClipModel())
            splitClipAt(selectedClip_.trackId, c->id, engine.transport().position.load());
    }

    /** Trim gestures (left edge moves start+offset, right edge moves length).
        Callers wrap in begin/endClipGesture like moves. */
    void trimClipLeft(const std::string& trackId, const std::string& clipId,
                      int64_t newStart, const engine::ClipModel& original)
    {
        newStart = juce::jlimit<int64_t>(
            std::max<int64_t>(0, original.start - original.offset), // can't slip before source
            original.start + original.length - 1, newStart);
        const int64_t delta = newStart - original.start;
        undo.record(project.setClipField(trackId, clipId, "start", newStart));
        undo.record(project.setClipField(trackId, clipId, "offset", original.offset + delta));
        undo.record(project.setClipField(trackId, clipId, "length", original.length - delta));
        localEdited();
    }
    void trimClipRight(const std::string& trackId, const std::string& clipId,
                       int64_t newEnd, const engine::ClipModel& original)
    {
        const int64_t length = std::max<int64_t>(1, newEnd - original.start);
        undo.record(project.setClipField(trackId, clipId, "length", length));
        localEdited();
    }

    // ---- clip clipboard (local; copy/paste via context menu) -----------------

    bool hasClipboard() const { return clipboard_.isObject(); }

    void copyClip(const std::string& trackId, const std::string& clipId)
    {
        clipboard_ = project.clipVar(trackId, clipId);
        if (hasClipboard()) toast("clip copied");
    }

    void pasteClip(const std::string& trackId, int64_t atSample)
    {
        if (!hasClipboard()) { toast("clipboard is empty"); return; }
        juce::var clip = clipboard_.clone();
        clip.getDynamicObject()->setProperty(
            "id", "c-" + juce::Uuid().toDashedString().substring(0, 8));
        clip.getDynamicObject()->setProperty("start", (double) std::max<int64_t>(0, atSample));
        project.insertClipVar(trackId, clip);
        crdt::EditRecord rec { "paste clip" };
        rec.added.push_back({ trackId, clip });
        undo.record(std::move(rec));
        localEdited();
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

    // ---- §7.2 save + version history ----------------------------------------

    void performSave()
    {
        if (!session.isConnected()) { toast("offline — the op log still has everything"); return; }
        session.saveVersion("save by " + juce::String(project.userId()));
    }

    /** Track/clip-level diff summary: a version's doc vs the current one. */
    juce::String diffSummary(const crdt::Bytes& versionDocBytes) const
    {
        crdt::ProjectDoc old("diff-view");
        old.doc().applyUpdate(versionDocBytes);
        const auto oldModel = old.toModel();

        const auto findTrack = [](const engine::ProjectModel& m, const std::string& id)
            -> const engine::TrackModel* {
            for (const auto& t : m.tracks) if (t.id == id) return &t;
            return nullptr;
        };
        juce::String out;
        int unchanged = 0;
        for (const auto& t : model.tracks)
        {
            const auto* was = findTrack(oldModel, t.id);
            if (was == nullptr) { out << "+ track " << t.id << " (" << (int) t.clips.size() << " clips)\n"; continue; }
            int added = 0, removed = 0, changed = 0;
            for (const auto& c : t.clips)
            {
                const engine::ClipModel* wc = nullptr;
                for (const auto& oc : was->clips) if (oc.id == c.id) wc = &oc;
                if (wc == nullptr) ++added;
                else if (wc->start != c.start || wc->length != c.length
                         || wc->gainDb != c.gainDb || wc->offset != c.offset) ++changed;
            }
            for (const auto& oc : was->clips)
            {
                bool still = false;
                for (const auto& c : t.clips) if (c.id == oc.id) still = true;
                if (!still) ++removed;
            }
            const bool mixerChanged = was->gainDb != t.gainDb || was->pan != t.pan;
            const bool chainChanged = was->chain.size() != t.chain.size();
            if (added || removed || changed || mixerChanged || chainChanged)
                out << "~ track " << t.id << ": " << added << " clips added, " << removed
                    << " removed, " << changed << " edited"
                    << (mixerChanged ? ", mixer changed" : "")
                    << (chainChanged ? ", chain changed" : "") << "\n";
            else ++unchanged;
        }
        for (const auto& t : oldModel.tracks)
            if (findTrack(model, t.id) == nullptr) out << "- track " << t.id << " (deleted since)\n";
        if (unchanged > 0) out << juce::String(unchanged) << " track(s) unchanged\n";
        return out.isEmpty() ? "no differences" : out;
    }

    // ---- plugin chain (P4 UI): slots, params, editor, chips, freeze ---------

    void scanPlugins()
    {
        toast("scanning plugins…");
        std::thread([this] {
            catalog.scanAll();
            juce::MessageManager::callAsync([this] {
                toast(std::to_string(catalog.plugins().size()) + " plugins in catalog");
                recompile(); // NotInstalled slots may now resolve
            });
        }).detach();
    }

    void addPlugin(const std::string& trackId, const plugins::PluginInfo& info)
    {
        double maxOrd = 0;
        for (const auto& t : model.tracks)
            if (t.id == trackId)
                for (const auto& s : t.chain) maxOrd = std::max(maxOrd, s.ord);
        project.addPluginSlot(trackId, "s-" + juce::Uuid().toDashedString().substring(0, 8).toStdString(),
                              info.name.toStdString(), info.vendor.toStdString(), maxOrd + 1);
        localEdited();
    }

    void removePlugin(const std::string& trackId, const std::string& slotId)
    {
        if (session.isLockedByPeer(slotId)) { toast("locked by " + session.locks().at(slotId)); return; }
        project.removePluginSlot(trackId, slotId);
        localEdited();
    }

    /** Param slider gesture: sandbox + CRDT (peers' engines follow live). */
    void setPluginParamGesture(const std::string& trackId, const std::string& slotId,
                               int index, double value)
    {
        plugins.setParam(slotId, index, value);
        project.setPluginParam(trackId, slotId, index, value);
        session.flushLocal();
        // no full recompile per tick: the sandbox applies the param directly
    }

    /** Open the native editor (lives in the sandbox process). Editor lock
        (§5.2) guards blob-state plugins against concurrent editing. */
    void openPluginEditor(const std::string& trackId, const std::string& slotId)
    {
        if (session.isLockedByPeer(slotId)) { toast("editor locked by " + session.locks().at(slotId)); return; }
        auto* p = plugins.proxy(slotId);
        if (p == nullptr) { toast("plugin not running here"); return; }
        if (session.isConnected()) session.sendLock("acquire", slotId, "pluginSlot");
        editorTrack_[slotId] = trackId;
        p->setEditorVisible(true);
    }

    void restartPlugin(const std::string& slotId)
    {
        toast(plugins.restart(slotId, lastBlobB64_[slotId]) ? "plugin restarted"
                                                            : "restart failed");
    }

    void freezeTrack(const std::string& trackId, bool freeze)
    {
        if (stems == nullptr) { toast("connect to a server to freeze (stems upload)"); return; }
        if (freeze) stems->requestFreeze(trackId);
        else { stems->requestUnfreeze(trackId); localEdited(); }
    }

    // ---- track mixer / identity ops (U2 headers) ------------------------------

    void setTrackMute(const std::string& trackId, bool on)
    {
        undo.record(project.setMuteSolo(trackId, "mute", on));
        localEdited();
    }
    void setTrackSolo(const std::string& trackId, bool on)
    {
        undo.record(project.setMuteSolo(trackId, "solo", on));
        localEdited();
    }
    void setTrackColor(const std::string& trackId, const juce::String& hex)
    {
        undo.record(project.setTrackField(trackId, "color", hex));
        localEdited();
    }
    void renameTrack(const std::string& trackId, const juce::String& name)
    {
        if (name.isEmpty()) return;
        undo.record(project.setTrackField(trackId, "name", name));
        localEdited();
    }
    /** Header fader/pan drags: wrap in begin/endMixGesture for one undo step. */
    void beginMixGesture() { undo.beginGesture(); }
    void setTrackGainPan(const std::string& trackId, double gainDb, double pan)
    {
        undo.record(project.setMixer(trackId, juce::jlimit(-60.0, 6.0, gainDb),
                                     juce::jlimit(-1.0, 1.0, pan)));
        localEdited();
    }
    void endMixGesture() { undo.endGesture(); }

    // ---- U5 MIDI ops -----------------------------------------------------------

    void addInstrumentTrack(const juce::String& name)
    {
        project.initProjectIfEmpty(sampleRate());
        double maxOrd = 0;
        for (const auto& t : model.tracks) maxOrd = std::max(maxOrd, t.ord);
        const std::string id = "i-" + juce::Uuid().toDashedString().substring(0, 8).toStdString();
        project.addTrack(id, name.toStdString(), maxOrd + 1, "instrument");
        project.setTrackField(id, "color", "#911eb4"); // conventional: purple-ish
        localEdited();
    }

    void addMidiClip(const std::string& trackId, int64_t start, int64_t length)
    {
        undo.record(project.addMidiClip(trackId,
            "c-" + juce::Uuid().toDashedString().substring(0, 8).toStdString(), start, length));
        localEdited();
    }

    /** Note edits share the clip-level lock (peer editing the same clip). */
    void addNote(const std::string& trackId, const std::string& clipId,
                 int pitch, int64_t start, int64_t length, int velocity)
    {
        if (session.isLockedByPeer(clipId)) { toast("clip locked by " + session.locks().at(clipId)); return; }
        undo.record(project.addNote(trackId, clipId,
            "n-" + juce::Uuid().toDashedString().substring(0, 8).toStdString(),
            pitch, start, length, velocity));
        localEdited();
    }

    void removeNote(const std::string& trackId, const std::string& clipId,
                    const std::string& noteId)
    {
        if (session.isLockedByPeer(clipId)) { toast("clip locked by " + session.locks().at(clipId)); return; }
        undo.record(project.removeNote(trackId, clipId, noteId));
        localEdited();
    }

    /** Drag gestures call this repeatedly inside begin/endMixGesture. */
    void setNoteField(const std::string& trackId, const std::string& clipId,
                      const std::string& noteId, const char* key, double value)
    {
        undo.record(project.setNoteField(trackId, clipId, noteId, key, value));
        localEdited();
    }

    // ---- U4 routing ops --------------------------------------------------------

    void addBusTrack(const juce::String& name, const std::string& kind)
    {
        project.initProjectIfEmpty(sampleRate());
        double maxOrd = 0;
        for (const auto& t : model.tracks) maxOrd = std::max(maxOrd, t.ord);
        const std::string id = (kind == "bus" ? "b-" : "r-")
                               + juce::Uuid().toDashedString().substring(0, 8).toStdString();
        project.addTrack(id, name.toStdString(), maxOrd + 1, kind);
        // conventional tinting (Logic: aux yellow-ish); user can recolor
        project.setTrackField(id, "color", kind == "bus" ? "#d0a02b" : "#46b8b0");
        localEdited();
    }

    void setTrackOutput(const std::string& trackId, const std::string& targetId)
    {
        undo.record(project.setTrackOutput(trackId, targetId));
        localEdited();
    }

    void setSendLevel(const std::string& trackId, const std::string& returnId,
                      double levelDb, bool preFader = false)
    {
        undo.record(project.setSend(trackId, returnId, juce::jlimit(-60.0, 6.0, levelDb),
                                    preFader));
        localEdited();
    }

    /** Master fader (project setting — shared, like a console's main fader).
        Not undoable (settings edits aren't in the undo history). */
    void setMasterGain(double gainDb)
    {
        project.setSetting("masterGain", juce::jlimit(-60.0, 6.0, gainDb));
        localEdited();
    }

    /** Drag-reorder: place between neighbours via fractional index (C2). */
    void reorderTrack(const std::string& trackId, int newRow)
    {
        std::vector<const engine::TrackModel*> others;
        for (const auto& t : model.tracks)
            if (t.id != trackId) others.push_back(&t);
        newRow = juce::jlimit(0, (int) others.size(), newRow);
        const double before = newRow > 0 ? others[(size_t) newRow - 1]->ord : 0.0;
        const double after = newRow < (int) others.size() ? others[(size_t) newRow]->ord
                                                          : before + 2.0;
        undo.record(project.setTrackField(trackId, "ord", (before + after) / 2.0));
        localEdited();
    }

    // ---- record-arm (U2: local state; record captures ALL armed tracks) -------

    bool isArmed(const std::string& trackId) const { return armed_.count(trackId) > 0; }
    void toggleArm(const std::string& trackId)
    {
        if (!isAudioTrack(trackId)) { toast("only audio tracks record"); return; }
        if (!armed_.erase(trackId)) armed_.insert(trackId);
        notify();
    }

    bool isAudioTrack(const std::string& trackId) const
    {
        for (const auto& t : model.tracks)
            if (t.id == trackId) return t.kind == engine::TrackKind::Audio;
        return false;
    }
    const std::set<std::string>& armedTracks() const { return armed_; }

    // ---- recording take flow (§4.3): placeholder -> record -> land ----------

    bool isRecording() const
    {
        for (const auto& r : recorders_)
            if (r.recording()) return true;
        return false;
    }

    // ---- §4.4 per-track LIVE monitor (one track at a time, local-only) ------

    const std::string& monitoredTrack() const { return monitoredTrack_; }

    /** Toggle: monitoring the same track again turns it off; a different
        track moves the monitor there. Recompiles so the RT snapshot routes
        live input into that track's chain. */
    void toggleMonitor(const std::string& trackId)
    {
        monitoredTrack_ = (monitoredTrack_ == trackId) ? std::string() : trackId;
        recompile();
        toast(monitoredTrack_.empty() ? "monitor off"
                                      : "monitoring through " + monitoredTrack_);
    }

    // ---- buffer size (system setting, §9) ------------------------------------

    juce::Array<int> availableBufferSizes() const
    {
        if (auto* dev = deviceManager.getCurrentAudioDevice())
            return dev->getAvailableBufferSizes();
        return {};
    }

    /** Apply live + persist. Returns the size actually granted. */
    int setBufferSize(int samples)
    {
        const int granted = applyBufferSize(samples);
        if (granted > 0) config.set("bufferSize", granted);
        return granted;
    }

    /** U2: punch in on EVERY armed track (standard record model). If nothing
        is armed, the selected track is armed as a convenience. Each armed
        track gets its own recorder + placeholder clip peers see live. */
    bool startRecording()
    {
        if (isRecording() || model.tracks.empty()) return false;
        if (armed_.empty())
        {
            const auto fallback = !selectedTrack_.empty() ? selectedTrack_
                                                          : model.tracks.front().id;
            armed_.insert(fallback);
            toast("armed " + fallback + " (nothing was record-armed)");
        }

        const int64_t punchIn = engine.transport().position.load();
        const juce::File dir = juce::File::getSpecialLocation(juce::File::tempDirectory)
                                   .getChildFile("daw-takes");
        dir.createDirectory();

        int slot = 0;
        undo.beginGesture(); // all placeholders = one undo step
        for (const auto& trackId : armed_)
        {
            if (slot >= kMaxRecorders) { toast("armed-track limit is 8; extras skipped"); break; }
            const juce::File take = dir.getChildFile(
                "take-" + juce::Uuid().toDashedString().substring(0, 8) + ".wav");
            if (!recorders_[slot].start(take, sampleRate(), 2, punchIn)) continue;
            recSlots_[slot].trackId = trackId;
            recSlots_[slot].clipId = "c-" + juce::Uuid().toDashedString().substring(0, 8).toStdString();
            undo.record(project.addClip(trackId, recSlots_[slot].clipId, "", punchIn,
                                        (int64_t) sampleRate())); // 1s placeholder, grows at punch-out
            ++slot;
        }
        undo.endGesture();
        if (slot == 0) return false;
        engine.transport().playing = true;
        localEdited();
        toast("recording " + std::to_string(slot) + " track(s)…");
        return true;
    }

    /** Punch out every active recorder: compensate reported device latency,
        land takes locally (instantly playable), upload in the background. */
    void stopRecording()
    {
        if (!isRecording()) return;
        int inLat = 0, outLat = 0;
        if (auto* dev = deviceManager.getCurrentAudioDevice())
        {
            inLat = dev->getInputLatencyInSamples();
            outLat = dev->getOutputLatencyInSamples();
        }

        uint64_t overruns = 0;
        int landed = 0;
        undo.beginGesture(); // punch-out finalization = one undo step
        for (int i = 0; i < kMaxRecorders; ++i)
        {
            if (!recorders_[i].recording()) continue;
            const auto take = recorders_[i].stop();
            overruns += recorders_[i].overruns();
            const auto& [trackId, clipId] = recSlots_[i];

            const int64_t start = engine::compensatedClipStart(take.punchInSample, inLat, outLat);
            const juce::String ref = net::TransferManager::hashFile(take.file);
            cache.load(ref.toStdString(), take.file); // playable locally right now

            undo.record(project.setClipField(trackId, clipId, "start", start));
            undo.record(project.setClipField(trackId, clipId, "length", take.lengthSamples));
            undo.record(project.setClipAssetRef(trackId, clipId, ref.toStdString()));

            if (transfers != nullptr) // background upload; peers download on arrival
                std::thread([tm = transfers.get(), file = take.file] { tm->upload(file); }).detach();
            recSlots_[i] = {};
            ++landed;
        }
        undo.endGesture();
        localEdited();
        toast("landed " + std::to_string(landed) + " take(s)"
              + (overruns ? " — OVERRUNS!" : ""));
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
    SystemConfig config; // per-machine (§9); never enters the CRDT
    crdt::ProjectDoc project;
    net::SyncSession session;
    // undo depth is a per-user system setting (§7.3 "depth configurable")
    crdt::UndoEngine undo { project, (size_t) juce::jmax(8, (int) config.get("undoDepth", 512)) };
    static constexpr int kMaxRecorders = 8; // simultaneous armed tracks
    engine::Recorder recorders_[kMaxRecorders]; // RT iterates; idle = no-op
    std::unique_ptr<net::TransferManager> transfers;
    plugins::PluginCatalog catalog;
    PluginRuntime plugins;
    std::unique_ptr<render::StemService> stems;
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
        // decorate slots with per-machine install info (never in the CRDT)
        for (auto& t : model.tracks)
            for (auto& s : t.chain)
                s.bundlePath = plugins.bundlePathFor(s).toStdString();

        plugins.syncWithModel(model, sampleRate());
        plugins.applyModelState(model, [this](const std::string& ref) {
            juce::MemoryBlock mb;
            if (transfers != nullptr)
            {
                const auto f = transfers->download(juce::String(ref));
                if (f.existsAsFile()) f.loadFileAsData(mb);
            }
            return mb;
        });
        compiler.compileAndPublish(model);
        notify();
    }

    /** Resolve assets that appeared via remote ops: file: refs load from the
        local path (P1 flow); sha256: refs download from the asset store in
        the background (§4.3 placeholder -> playable). Unresolved clips stay
        placeholders (silent). */
    void resolveAssets()
    {
        for (const auto& t : project.toModel().tracks)
            for (const auto& c : t.clips)
            {
                if (cache.get(c.assetRef) != nullptr) continue;
                if (c.assetRef.rfind("file:", 0) == 0)
                    cache.load(c.assetRef, juce::File(juce::String(c.assetRef.substr(5))));
                else if (c.assetRef.rfind("sha256:", 0) == 0 && transfers != nullptr
                         && downloading_.insert(c.assetRef).second)
                {
                    std::thread([this, ref = c.assetRef] {
                        const juce::File f = transfers->download(juce::String(ref));
                        juce::MessageManager::callAsync([this, ref, f] {
                            downloading_.erase(ref);
                            if (f.existsAsFile())
                            {
                                cache.load(ref, f); // placeholder flips playable
                                recompile();
                            }
                        });
                    }).detach();
                }
            }
    }

    void notify()
    {
        if (onModelChanged) onModelChanged();
    }

    /** Editor closed: capture the opaque state (settle handled host-side),
        content-address it, repoint the CRDT blob (version+1, LWW §5.2),
        release the editor lock. */
    void captureBlobFor(const std::string& slotId)
    {
        auto* p = plugins.proxy(slotId);
        const auto it = editorTrack_.find(slotId);
        if (p == nullptr || it == editorTrack_.end()) return;
        const std::string trackId = it->second;
        editorTrack_.erase(it);
        if (session.isConnected()) session.sendLock("release", slotId, "pluginSlot");

        const juce::String b64 = p->getStateB64();
        if (b64.isEmpty() || transfers == nullptr) return;
        lastBlobB64_[slotId] = b64; // crash-restart restore source

        juce::MemoryOutputStream bytes;
        juce::Base64::convertFromBase64(bytes, b64);
        const auto tmp = juce::File::getSpecialLocation(juce::File::tempDirectory)
                             .getChildFile("blob-" + juce::String(slotId) + ".bin");
        tmp.replaceWithData(bytes.getData(), bytes.getDataSize());
        const auto up = transfers->upload(tmp);
        tmp.deleteFile();
        if (!up.ok) { toast("blob upload failed"); return; }

        int64_t version = 0;
        for (const auto& t : model.tracks)
            for (const auto& s : t.chain)
                if (s.id == slotId) version = s.blobVersion;
        plugins.noteBlobApplied(slotId, version + 1); // don't re-apply our own state
        project.setPluginBlob(trackId, slotId, up.assetRef.toStdString(), version + 1);
        localEdited();
    }

    void toast(const std::string& msg)
    {
        if (onToast) onToast(juce::String(msg));
    }

    void report(const crdt::UndoReport& r, const char* what)
    {
        if (!r.lockCollisions.empty()) // §7.3: surfaced, never forced
            toast(std::string(what) + " skipped \"" + r.lockCollisions.front().first
                  + "\" — locked by " + r.lockCollisions.front().second
                  + (r.lockCollisions.size() > 1
                         ? " (+" + std::to_string(r.lockCollisions.size() - 1) + " more)" : "")
                  + "; try again when they finish");
        else if (!r.skippedFields.empty() || !r.skippedStructural.empty())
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

        // plugin sandboxes: health chips + editor-close -> blob capture (§5.2)
        for (const auto& slotId : plugins.pollHealthAndEditors())
            captureBlobFor(slotId);
        if (stems != nullptr) stems->poll(model); // §5.3 auto-stem debounce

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
    void audioDeviceIOCallbackWithContext(const float* const* inputs, int numInputs,
                                          float* const* outputs, int numOutputs,
                                          int numSamples,
                                          const juce::AudioIODeviceCallbackContext&) override
    {
        // §4.4: monitored track hears live input through its chain, inside
        // the engine's per-track render (one pass, PDC skipped there)
        engine.setLiveInput(inputs, numInputs);
        engine.render(outputs, numOutputs, numSamples);
        engine.setLiveInput(nullptr, 0); // pointers die with this callback
        for (auto& r : recorders_) // each no-ops unless recording (U2 multitrack)
            r.captureBlock(inputs, numInputs, numSamples);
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
    int applyBufferSize(int samples)
    {
        auto setup = deviceManager.getAudioDeviceSetup();
        setup.bufferSize = samples;
        const auto err = deviceManager.setAudioDeviceSetup(setup, true);
        if (err.isNotEmpty()) return 0;
        auto* dev = deviceManager.getCurrentAudioDevice();
        return dev != nullptr ? dev->getCurrentBufferSizeSamples() : 0;
    }

    std::string monitoredTrack_; // §4.4: message thread; compiled into snapshots
    std::string selectedTrack_;  // local UI selection (record target, chain panel)
    ClipRef selectedClip_;       // local UI selection (shortcut target)
    juce::var clipboard_;        // copied clip (plain data, local-only)
    struct RecSlot { std::string trackId, clipId; };
    RecSlot recSlots_[kMaxRecorders];
    std::set<std::string> armed_; // record-arm (local, never synced)
    std::set<std::string> downloading_; // in-flight asset downloads (message thread)
    std::map<std::string, std::string> editorTrack_; // open editor -> its track
    std::map<std::string, juce::String> lastBlobB64_; // restart restore source
};

} // namespace daw::app
