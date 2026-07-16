// PLAN.md §2.4 schema over YrsDoc — the C++ mirror of spikes/sync/src/schema.js.
// Same shape byte-for-byte on the wire: project { settings, tracks: Map<id,
// Track{ord, clips: Map<id, Clip>, chain, mixer}>, meta }.
//
// toModel() converts the CRDT doc into the plain ProjectModel the snapshot
// Compiler consumes. Read path goes through JSON (ymap_get_json) + juce::JSON:
// at P1 scale (arrangement metadata, not audio) this is microseconds, and it
// keeps the FFI surface small. Times are in samples at P1.
#pragma once

#include "YrsDoc.h"
#include "EditRecord.h"
#include "../engine/Model.h"
#include <juce_core/juce_core.h>
#include <algorithm>
#include <deque>

namespace daw::crdt
{

class ProjectDoc
{
public:
    explicit ProjectDoc(const std::string& userId)
        : userId_(userId), origin_("user:" + userId) {}

    YrsDoc& doc() { return doc_; }
    const std::string& userId() const { return userId_; }

    /** Create the root structure if this replica hasn't seen one (schema.js initProject). */
    void initProjectIfEmpty(double sampleRate = 48000.0)
    {
        Branch* project = doc_.rootMap("project");
        doc_.transact(origin_, [&](YTransaction* txn) {
            if (ymap_len(project, txn) > 0) return;

            // NOTE: all numerics as Y_JSON_NUM (float64). yinput_long encodes
            // a BigInt on the wire, which real Yjs surfaces as `48000n` — not
            // interchangeable with JS numbers written by the web tooling.
            const char* settingsKeys[] = { "tempo", "timeSig", "sampleRate", "trackSoftCap" };
            YInput settingsVals[] = {
                yinput_float(120.0), yinput_string("4/4"),
                yinput_float(sampleRate), yinput_float(64),
            };
            YInput settings = yinput_ymap((char**) settingsKeys, settingsVals, 4);
            ymap_insert(project, txn, "settings", &settings);

            YInput tracks = yinput_ymap(nullptr, nullptr, 0);
            ymap_insert(project, txn, "tracks", &tracks);
            YInput meta = yinput_ymap(nullptr, nullptr, 0);
            ymap_insert(project, txn, "meta", &meta);
        });
    }

    /** kind: "audio" (default), "bus", or "return" (U4 routing). */
    void addTrack(const std::string& id, const std::string& name, double ord,
                  const std::string& kind = "audio")
    {
        Branch* project = doc_.rootMap("project");
        doc_.transact(origin_, [&](YTransaction* txn) {
            Branch* tracks = YrsDoc::childMap(project, txn, "tracks");

            const char* mixerKeys[] = { "gain", "pan" };
            YInput mixerVals[] = { yinput_float(0.0), yinput_float(0.0) };

            const char* trackKeys[] = { "id", "name", "type", "ord", "clips", "chain",
                                        "mixer", "sends" };
            YInput trackVals[] = {
                yinput_string(id.c_str()), yinput_string(name.c_str()),
                yinput_string(kind.c_str()), yinput_float(ord),
                yinput_ymap(nullptr, nullptr, 0), // clips
                yinput_ymap(nullptr, nullptr, 0), // chain
                yinput_ymap((char**) mixerKeys, mixerVals, 2),
                yinput_ymap(nullptr, nullptr, 0), // sends: returnId -> {level, pre}
            };
            YInput track = yinput_ymap((char**) trackKeys, trackVals, 8);
            ymap_insert(tracks, txn, id.c_str(), &track);
        });
    }

    /** U4 routing: where this track's post-fader output goes ("" = master).
        Undoable track-scope field. */
    EditRecord setTrackOutput(const std::string& trackId, const std::string& targetId)
    {
        return setTrackField(trackId, "output",
                             targetId.empty() ? juce::var() : juce::var(juce::String(targetId)));
    }

    /** U4 sends: set (or update) a tap to a return track. Undoable. */
    EditRecord setSend(const std::string& trackId, const std::string& returnId,
                       double levelDb, bool preFader)
    {
        EditRecord rec { "send" };
        const juce::var before = trackVar(trackId).getProperty("sends", juce::var())
                                     .getProperty(juce::Identifier(returnId), juce::var());
        withTrack(trackId, [&](Branch* track, YTransaction* txn) {
            Branch* sends = YrsDoc::childMap(track, txn, "sends");
            if (sends == nullptr) // older tracks predate the sends map
            {
                YInput empty = yinput_ymap(nullptr, nullptr, 0);
                ymap_insert(track, txn, "sends", &empty);
                sends = YrsDoc::childMap(track, txn, "sends");
            }
            const char* keys[] = { "level", "pre" };
            YInput vals[] = { yinput_float(levelDb), yinput_bool(preFader ? 1 : 0) };
            YInput send = yinput_ymap((char**) keys, vals, 2);
            ymap_insert(sends, txn, returnId.c_str(), &send);
        });
        // selective inverse: field-style record over the send's two values
        rec.fields.push_back({ trackId, kSendScopePrefix + returnId, "level",
                               before.getProperty("level", juce::var()), levelDb });
        rec.fields.push_back({ trackId, kSendScopePrefix + returnId, "pre",
                               before.getProperty("pre", juce::var()), preFader });
        return rec;
    }

    void removeSend(const std::string& trackId, const std::string& returnId)
    {
        withTrack(trackId, [&](Branch* track, YTransaction* txn) {
            if (Branch* sends = YrsDoc::childMap(track, txn, "sends"))
                ymap_remove(sends, txn, returnId.c_str());
        });
    }

    EditRecord addClip(const std::string& trackId, const std::string& id,
                       const std::string& assetRef, int64_t start, int64_t length,
                       double gainDb = 0.0)
    {
        auto* obj = new juce::DynamicObject();
        obj->setProperty("id", juce::String(id));
        obj->setProperty("assetRef", assetRef.empty() ? juce::var() : juce::var(juce::String(assetRef)));
        obj->setProperty("start", (double) start);
        obj->setProperty("offset", 0.0);
        obj->setProperty("length", (double) length);
        obj->setProperty("gain", gainDb);
        obj->setProperty("fadeIn", 0.0);
        obj->setProperty("fadeOut", 0.0);
        const juce::var clip(obj);

        insertClipVar(trackId, clip);
        EditRecord rec { "add clip" };
        rec.added.push_back({ trackId, clip });
        return rec;
    }

    /** Field-level LWW updates — move/trim/gain gestures land here. */
    EditRecord setClipField(const std::string& trackId, const std::string& clipId,
                            const char* key, int64_t value)
    {
        return setClipField(trackId, clipId, key, (double) value); // JS-number wire semantics
    }
    EditRecord setClipField(const std::string& trackId, const std::string& clipId,
                            const char* key, double value)
    {
        EditRecord rec { std::string("edit clip ") + key };
        rec.fields.push_back({ trackId, clipId, key,
                               clipVar(trackId, clipId).getProperty(key, juce::var()),
                               juce::var(value) });
        YInput in = yinput_float(value);
        setClipInput(trackId, clipId, key, in);
        return rec;
    }

    EditRecord removeClip(const std::string& trackId, const std::string& clipId)
    {
        EditRecord rec { "remove clip" };
        const juce::var snapshot = clipVar(trackId, clipId); // plain-data inverse (C2)
        if (snapshot.isObject()) rec.removed.push_back({ trackId, snapshot });
        withTrack(trackId, [&](Branch* track, YTransaction* txn) {
            Branch* clips = YrsDoc::childMap(track, txn, "clips");
            ymap_remove(clips, txn, clipId.c_str());
        });
        return rec;
    }

    /** Track-top-level LWW field (name, color, ord). Undoable. */
    EditRecord setTrackField(const std::string& trackId, const char* key, const juce::var& value)
    {
        EditRecord rec { std::string("track ") + key };
        rec.fields.push_back({ trackId, kTrackScope, key,
                               trackVar(trackId).getProperty(key, juce::var()), value });
        withTrack(trackId, [&](Branch* track, YTransaction* txn) {
            YInput in = varToInput(value);
            ymap_insert(track, txn, key, &in);
        });
        return rec;
    }

    /** Mute/solo are shared mixer state (everyone hears the same mix). */
    EditRecord setMuteSolo(const std::string& trackId, const char* key, bool on)
    {
        EditRecord rec { key };
        rec.fields.push_back({ trackId, "", key,
                               mixerVar(trackId).getProperty(key, false), juce::var(on) });
        withTrack(trackId, [&](Branch* track, YTransaction* txn) {
            if (Branch* mixer = YrsDoc::childMap(track, txn, "mixer"))
            {
                YInput v = yinput_bool(on ? 1 : 0);
                ymap_insert(mixer, txn, key, &v);
            }
        });
        return rec;
    }

    EditRecord setMixer(const std::string& trackId, double gainDb, double pan)
    {
        EditRecord rec { "mixer" };
        const juce::var before = mixerVar(trackId);
        rec.fields.push_back({ trackId, "", "gain", before.getProperty("gain", 0.0), gainDb });
        rec.fields.push_back({ trackId, "", "pan", before.getProperty("pan", 0.0), pan });
        withTrack(trackId, [&](Branch* track, YTransaction* txn) {
            Branch* mixer = YrsDoc::childMap(track, txn, "mixer");
            YInput g = yinput_float(gainDb), p = yinput_float(pan);
            ymap_insert(mixer, txn, "gain", &g);
            ymap_insert(mixer, txn, "pan", &p);
        });
        return rec;
    }

    // ---- U5 MIDI clips + notes -----------------------------------------------

    /** A MIDI clip: no asset, notes live in a nested "midi" map. */
    EditRecord addMidiClip(const std::string& trackId, const std::string& id,
                           int64_t start, int64_t length)
    {
        withTrack(trackId, [&](Branch* track, YTransaction* txn) {
            Branch* clips = YrsDoc::childMap(track, txn, "clips");
            const char* keys[] = { "id", "assetRef", "start", "offset", "length",
                                   "gain", "fadeIn", "fadeOut", "midi" };
            YInput vals[] = {
                yinput_string(id.c_str()), yinput_null(),
                yinput_float((double) start), yinput_float(0),
                yinput_float((double) length), yinput_float(0), yinput_float(0),
                yinput_float(0), yinput_ymap(nullptr, nullptr, 0),
            };
            YInput clip = yinput_ymap((char**) keys, vals, 9);
            ymap_insert(clips, txn, id.c_str(), &clip);
        });
        EditRecord rec { "add MIDI clip" };
        rec.added.push_back({ trackId, clipVar(trackId, id) });
        return rec;
    }

    EditRecord addNote(const std::string& trackId, const std::string& clipId,
                       const std::string& noteId, int pitch, int64_t start,
                       int64_t length, int velocity)
    {
        withClipBranch(trackId, clipId, [&](Branch* clip, YTransaction* txn) {
            Branch* midi = YrsDoc::childMap(clip, txn, "midi");
            if (midi == nullptr) return;
            const char* keys[] = { "id", "pitch", "start", "length", "vel" };
            YInput vals[] = {
                yinput_string(noteId.c_str()), yinput_float(pitch),
                yinput_float((double) start), yinput_float((double) length),
                yinput_float(velocity),
            };
            YInput note = yinput_ymap((char**) keys, vals, 5);
            ymap_insert(midi, txn, noteId.c_str(), &note);
        });
        EditRecord rec { "add note" };
        rec.addedNotes.push_back({ trackId, clipId, noteVar(trackId, clipId, noteId) });
        return rec;
    }

    EditRecord removeNote(const std::string& trackId, const std::string& clipId,
                          const std::string& noteId)
    {
        EditRecord rec { "remove note" };
        const juce::var snapshot = noteVar(trackId, clipId, noteId);
        if (snapshot.isObject()) rec.removedNotes.push_back({ trackId, clipId, snapshot });
        removeNoteRaw(trackId, clipId, noteId);
        return rec;
    }

    /** Note field LWW (move/resize/velocity). Undoable via note scope. */
    EditRecord setNoteField(const std::string& trackId, const std::string& clipId,
                            const std::string& noteId, const char* key, double value)
    {
        EditRecord rec { std::string("note ") + key };
        rec.fields.push_back({ trackId, kNoteScopePrefix + clipId + ":" + noteId, key,
                               noteVar(trackId, clipId, noteId).getProperty(key, juce::var()),
                               juce::var(value) });
        withClipBranch(trackId, clipId, [&](Branch* clip, YTransaction* txn) {
            Branch* midi = YrsDoc::childMap(clip, txn, "midi");
            if (Branch* note = midi ? YrsDoc::childMap(midi, txn, noteId.c_str()) : nullptr)
            {
                YInput in = yinput_float(value);
                ymap_insert(note, txn, key, &in);
            }
        });
        return rec;
    }

    juce::var noteVar(const std::string& trackId, const std::string& clipId,
                      const std::string& noteId) const
    {
        return clipVar(trackId, clipId).getProperty("midi", juce::var())
            .getProperty(juce::Identifier(noteId), juce::var());
    }

    void insertNoteVar(const std::string& trackId, const std::string& clipId,
                       const juce::var& note)
    {
        const std::string id = note.getProperty("id", "").toString().toStdString();
        if (id.empty()) return;
        addNote(trackId, clipId, id,
                (int) (double) note.getProperty("pitch", 60.0),
                (int64_t) (double) note.getProperty("start", 0.0),
                (int64_t) (double) note.getProperty("length", 0.0),
                (int) (double) note.getProperty("vel", 100.0));
    }

    void removeNoteRaw(const std::string& trackId, const std::string& clipId,
                       const std::string& noteId)
    {
        withClipBranch(trackId, clipId, [&](Branch* clip, YTransaction* txn) {
            if (Branch* midi = YrsDoc::childMap(clip, txn, "midi"))
                ymap_remove(midi, txn, noteId.c_str());
        });
    }

    /** Point a clip at (new) content — recorded take landing, blob repoint. */
    EditRecord setClipAssetRef(const std::string& trackId, const std::string& clipId,
                               const std::string& assetRef)
    {
        EditRecord rec { "set clip asset" };
        rec.fields.push_back({ trackId, clipId, "assetRef",
                               clipVar(trackId, clipId).getProperty("assetRef", juce::var()),
                               juce::var(juce::String(assetRef)) });
        YInput in = assetRef.empty() ? yinput_null() : yinput_string(assetRef.c_str());
        setClipInput(trackId, clipId, "assetRef", in);
        return rec;
    }

    /** Slip: shift the source-audio window without moving the clip. */
    EditRecord slipClip(const std::string& trackId, const std::string& clipId, int64_t deltaSamples)
    {
        const double before = (double) clipVar(trackId, clipId).getProperty("offset", 0.0);
        const double after = std::max(0.0, before + (double) deltaSamples);
        EditRecord rec { "slip clip" };
        rec.fields.push_back({ trackId, clipId, "offset", before, after });
        YInput in = yinput_float(after);
        setClipInput(trackId, clipId, key_offset, in);
        return rec;
    }

    EditRecord setFade(const std::string& trackId, const std::string& clipId,
                       bool fadeIn, int64_t samples)
    {
        return setClipField(trackId, clipId, fadeIn ? "fadeIn" : "fadeOut",
                            std::max<int64_t>(0, samples));
    }

    /** Split at a timeline position. Left keeps the id and fadeIn; right gets
        a new id, the remaining fadeOut, and a zero-fade boundary. */
    EditRecord splitClip(const std::string& trackId, const std::string& clipId,
                         int64_t atTimelineSample)
    {
        EditRecord rec { "split clip" };
        const juce::var orig = clipVar(trackId, clipId);
        if (!orig.isObject()) return rec;
        const auto start = (int64_t) (double) orig.getProperty("start", 0.0);
        const auto length = (int64_t) (double) orig.getProperty("length", 0.0);
        if (atTimelineSample <= start || atTimelineSample >= start + length)
            return rec; // no-op split outside the clip body

        const int64_t leftLen = atTimelineSample - start;
        juce::var left = orig.clone();
        left.getDynamicObject()->setProperty("length", (double) leftLen);
        left.getDynamicObject()->setProperty("fadeOut", 0.0);

        juce::var right = orig.clone();
        auto* r = right.getDynamicObject();
        r->setProperty("id", "c-" + juce::Uuid().toDashedString().substring(0, 8));
        r->setProperty("start", (double) atTimelineSample);
        r->setProperty("offset", (double) orig.getProperty("offset", 0.0) + (double) leftLen);
        r->setProperty("length", (double) (length - leftLen));
        r->setProperty("fadeIn", 0.0);

        // one transaction: remove original, insert both halves
        withTrack(trackId, [&](Branch* track, YTransaction* txn) {
            Branch* clips = YrsDoc::childMap(track, txn, "clips");
            ymap_remove(clips, txn, clipId.c_str());
            insertClipIntoBranch(clips, txn, left);
            insertClipIntoBranch(clips, txn, right);
        });

        rec.removed.push_back({ trackId, orig });
        rec.added.push_back({ trackId, left });
        rec.added.push_back({ trackId, right });
        return rec;
    }

    /** Join two clips that are contiguous on the timeline AND in the source
        audio (i.e. an un-split). Returns an empty record otherwise. */
    EditRecord joinClips(const std::string& trackId, const std::string& idA, const std::string& idB)
    {
        EditRecord rec { "join clips" };
        juce::var a = clipVar(trackId, idA), b = clipVar(trackId, idB);
        if (!a.isObject() || !b.isObject()) return rec;
        if ((double) a.getProperty("start", 0.0) > (double) b.getProperty("start", 0.0))
            std::swap(a, b); // a = left, b = right

        const double aStart = a.getProperty("start", 0.0), aLen = a.getProperty("length", 0.0);
        const double aOff = a.getProperty("offset", 0.0);
        const bool contiguous =
            (double) b.getProperty("start", 0.0) == aStart + aLen
            && (double) b.getProperty("offset", 0.0) == aOff + aLen
            && a.getProperty("assetRef", juce::var()) == b.getProperty("assetRef", juce::var());
        if (!contiguous) return rec;

        juce::var joined = a.clone();
        joined.getDynamicObject()->setProperty("length", aLen + (double) b.getProperty("length", 0.0));
        joined.getDynamicObject()->setProperty("fadeOut", b.getProperty("fadeOut", 0.0));

        const std::string leftId = a.getProperty("id", "").toString().toStdString();
        const std::string rightId = b.getProperty("id", "").toString().toStdString();
        withTrack(trackId, [&](Branch* track, YTransaction* txn) {
            Branch* clips = YrsDoc::childMap(track, txn, "clips");
            ymap_remove(clips, txn, leftId.c_str());
            ymap_remove(clips, txn, rightId.c_str());
            insertClipIntoBranch(clips, txn, joined);
        });

        rec.removed.push_back({ trackId, a });
        rec.removed.push_back({ trackId, b });
        rec.added.push_back({ trackId, joined });
        return rec;
    }

    // ---- plugin chain (P4, §5.1/§5.2; mirrors schema.js addPluginSlot) ------
    // Slot add/remove and param tweaks are deliberately outside the undo
    // history at P4 (param automation gets its own treatment later).

    void addPluginSlot(const std::string& trackId, const std::string& slotId,
                       const std::string& name, const std::string& vendor, double ord)
    {
        withTrack(trackId, [&](Branch* track, YTransaction* txn) {
            Branch* chain = YrsDoc::childMap(track, txn, "chain");
            if (chain == nullptr) return;

            const std::string ident = "{\"name\":\"" + name + "\",\"vendor\":\"" + vendor
                                      + "\",\"format\":\"VST3\"}";
            const char* blobKeys[] = { "version", "assetRef" };
            YInput blobVals[] = { yinput_float(0), yinput_null() };
            const char* keys[] = { "id", "ident", "ord", "ownerUserId", "params", "stateBlob" };
            YInput vals[] = {
                yinput_string(slotId.c_str()), yinput_string(ident.c_str()),
                yinput_float(ord), yinput_string(userId_.c_str()),
                yinput_ymap(nullptr, nullptr, 0), // params: index -> normalized (CRDT per-param)
                yinput_ymap((char**) blobKeys, blobVals, 2), // §5.2 version + LWW
            };
            YInput slot = yinput_ymap((char**) keys, vals, 6);
            ymap_insert(chain, txn, slotId.c_str(), &slot);
        });
    }

    void removePluginSlot(const std::string& trackId, const std::string& slotId)
    {
        withTrack(trackId, [&](Branch* track, YTransaction* txn) {
            if (Branch* chain = YrsDoc::childMap(track, txn, "chain"))
                ymap_remove(chain, txn, slotId.c_str());
        });
    }

    /** Per-parameter CRDT sync (§4.6): one LWW register per param index. */
    void setPluginParam(const std::string& trackId, const std::string& slotId,
                        int paramIndex, double normalized)
    {
        withSlot(trackId, slotId, [&](Branch* slot, YTransaction* txn) {
            if (Branch* params = YrsDoc::childMap(slot, txn, "params"))
            {
                const std::string key = std::to_string(paramIndex);
                YInput v = yinput_float(normalized);
                ymap_insert(params, txn, key.c_str(), &v);
            }
        });
    }

    /** Repoint the opaque state blob (§5.2): content-addressed bytes live in
        the asset store; the doc carries ref + a version counter for LWW. */
    void setPluginBlob(const std::string& trackId, const std::string& slotId,
                       const std::string& assetRef, int64_t version)
    {
        withSlot(trackId, slotId, [&](Branch* slot, YTransaction* txn) {
            if (Branch* blob = YrsDoc::childMap(slot, txn, "stateBlob"))
            {
                YInput r = assetRef.empty() ? yinput_null() : yinput_string(assetRef.c_str());
                YInput v = yinput_float((double) version);
                ymap_insert(blob, txn, "assetRef", &r);
                ymap_insert(blob, txn, "version", &v);
            }
        });
    }

    /** Whole track as a plain var (clips/chain/mixer/freeze included);
        void() if absent. The selective inverse for track deletion. */
    juce::var trackVar(const std::string& trackId) const
    {
        Branch* projectMap = const_cast<ProjectDoc*>(this)->doc_.rootMap("project");
        YTransaction* txn = doc_.readTxn();
        juce::var out;
        if (Branch* tracks = YrsDoc::childMap(projectMap, txn, "tracks"))
        {
            const std::string j = YrsDoc::jsonAt(tracks, txn, trackId.c_str());
            if (!j.empty()) out = juce::JSON::parse(juce::String(j));
        }
        YrsDoc::closeTxn(txn);
        return out;
    }

    /** Delete a whole track, capturing its full subtree as the inverse. */
    EditRecord removeTrack(const std::string& trackId)
    {
        EditRecord rec { "remove track" };
        const juce::var snapshot = trackVar(trackId);
        if (snapshot.isObject()) rec.removedTracks.push_back(snapshot);
        removeTrackRaw(trackId);
        return rec;
    }

    /** Remove without capturing an inverse (undo engine internal). */
    void removeTrackRaw(const std::string& trackId)
    {
        Branch* projectMap = doc_.rootMap("project");
        doc_.transact(origin_, [&](YTransaction* txn) {
            if (Branch* tracks = YrsDoc::childMap(projectMap, txn, "tracks"))
                ymap_remove(tracks, txn, trackId.c_str());
        });
    }

    /** Rebuild a deleted track from its plain-data snapshot, through the
        same tested primitives normal edits use (no generic recursion). */
    void restoreTrackVar(const juce::var& t)
    {
        const std::string id = t.getProperty("id", "").toString().toStdString();
        if (id.empty()) return;
        addTrack(id, t.getProperty("name", "").toString().toStdString(),
                 (double) t.getProperty("ord", 0.0),
                 t.getProperty("type", "audio").toString().toStdString());
        if (t.getProperty("output", juce::var()).isString())
            setTrackOutput(id, t.getProperty("output", "").toString().toStdString());
        if (t.getProperty("color", juce::var()).isString())
            setTrackField(id, "color", t.getProperty("color", ""));
        if (auto* sendsObj = t.getProperty("sends", juce::var()).getDynamicObject())
            for (const auto& sp : sendsObj->getProperties())
            {
                const auto level = sp.value.getProperty("level", juce::var());
                if (level.isDouble() || level.isInt() || level.isInt64())
                    setSend(id, sp.name.toString().toStdString(), (double) level,
                            (bool) sp.value.getProperty("pre", false));
            }

        const juce::var mixer = t.getProperty("mixer", juce::var());
        setMixer(id, (double) mixer.getProperty("gain", 0.0),
                 (double) mixer.getProperty("pan", 0.0));
        if ((bool) mixer.getProperty("mute", false)) setMuteSolo(id, "mute", true);
        if ((bool) mixer.getProperty("solo", false)) setMuteSolo(id, "solo", true);

        if (auto* clips = t.getProperty("clips", juce::var()).getDynamicObject())
            for (const auto& c : clips->getProperties())
                insertClipVar(id, c.value);

        if (auto* chain = t.getProperty("chain", juce::var()).getDynamicObject())
            for (const auto& sp : chain->getProperties())
            {
                const juce::var& s = sp.value;
                const auto ident = juce::JSON::parse(s.getProperty("ident", "{}").toString());
                const std::string slotId = s.getProperty("id", "").toString().toStdString();
                addPluginSlot(id, slotId,
                              ident.getProperty("name", "").toString().toStdString(),
                              ident.getProperty("vendor", "").toString().toStdString(),
                              (double) s.getProperty("ord", 0.0));
                if (auto* params = s.getProperty("params", juce::var()).getDynamicObject())
                    for (const auto& pp : params->getProperties())
                        setPluginParam(id, slotId, pp.name.toString().getIntValue(),
                                       (double) pp.value);
                const juce::var blob = s.getProperty("stateBlob", juce::var());
                const auto blobRef = blob.getProperty("assetRef", juce::var());
                if (blobRef.isString() && blobRef.toString().isNotEmpty())
                    setPluginBlob(id, slotId, blobRef.toString().toStdString(),
                                  (int64_t) blob.getProperty("version", 0));
            }

        const juce::var fr = t.getProperty("freeze", juce::var());
        if (fr.isObject())
            setTrackFreeze(id, fr.getProperty("stemRef", "").toString().toStdString(),
                           (int64_t) fr.getProperty("stemStart", 0),
                           (int64_t) fr.getProperty("stemLength", 0),
                           (double) fr.getProperty("fromOrd", 0.0),
                           (int64_t) fr.getProperty("version", 0),
                           (bool) fr.getProperty("manual", false));
    }

    /** Project-settings knob (synced; PLAN §9): tempo, trackSoftCap,
        autosaveMinutes, autosaveEdits, … */
    void setSetting(const char* key, double value)
    {
        Branch* projectMap = doc_.rootMap("project");
        doc_.transact(origin_, [&](YTransaction* txn) {
            if (Branch* settings = YrsDoc::childMap(projectMap, txn, "settings"))
            {
                YInput v = yinput_float(value);
                ymap_insert(settings, txn, key, &v);
            }
        });
    }

    juce::var settingsVar() const
    {
        Branch* projectMap = const_cast<ProjectDoc*>(this)->doc_.rootMap("project");
        YTransaction* txn = doc_.readTxn();
        const auto v = juce::JSON::parse(juce::String(YrsDoc::jsonAt(projectMap, txn, "settings")));
        YrsDoc::closeTxn(txn);
        return v;
    }

    /** §5.3 freeze / auto-stem state on a track. Fields are LWW; `version`
        increments per re-render so peers pick the newest stem. Not in the
        undo history (a render is derived data, not an edit). */
    void setTrackFreeze(const std::string& trackId, const std::string& stemRef,
                        int64_t stemStart, int64_t stemLength, double fromOrd,
                        int64_t version, bool manual)
    {
        withTrack(trackId, [&](Branch* track, YTransaction* txn) {
            const char* keys[] = { "stemRef", "stemStart", "stemLength",
                                   "fromOrd", "version", "manual" };
            YInput vals[] = {
                stemRef.empty() ? yinput_null() : yinput_string(stemRef.c_str()),
                yinput_float((double) stemStart), yinput_float((double) stemLength),
                yinput_float(fromOrd), yinput_float((double) version),
                yinput_bool(manual ? 1 : 0),
            };
            YInput freeze = yinput_ymap((char**) keys, vals, 6);
            ymap_insert(track, txn, "freeze", &freeze);
        });
    }

    void clearTrackFreeze(const std::string& trackId)
    {
        withTrack(trackId, [&](Branch* track, YTransaction* txn) {
            ymap_remove(track, txn, "freeze");
        });
    }

    // ---- plain-data reads / restores (undo engine + inverses) ---------------

    /** Whole clip as a plain juce::var; void() if absent. */
    juce::var clipVar(const std::string& trackId, const std::string& clipId) const
    {
        Branch* project = const_cast<ProjectDoc*>(this)->doc_.rootMap("project");
        YTransaction* txn = doc_.readTxn();
        juce::var out;
        Branch* tracks = YrsDoc::childMap(project, txn, "tracks");
        if (Branch* track = tracks ? YrsDoc::childMap(tracks, txn, trackId.c_str()) : nullptr)
            if (Branch* clips = YrsDoc::childMap(track, txn, "clips"))
            {
                const std::string j = YrsDoc::jsonAt(clips, txn, clipId.c_str());
                if (!j.empty()) out = juce::JSON::parse(juce::String(j));
            }
        YrsDoc::closeTxn(txn);
        return out;
    }

    juce::var mixerVar(const std::string& trackId) const
    {
        Branch* project = const_cast<ProjectDoc*>(this)->doc_.rootMap("project");
        YTransaction* txn = doc_.readTxn();
        juce::var out;
        Branch* tracks = YrsDoc::childMap(project, txn, "tracks");
        if (Branch* track = tracks ? YrsDoc::childMap(tracks, txn, trackId.c_str()) : nullptr)
        {
            const std::string j = YrsDoc::jsonAt(track, txn, "mixer");
            if (!j.empty()) out = juce::JSON::parse(juce::String(j));
        }
        YrsDoc::closeTxn(txn);
        return out;
    }

    /** Remove without capturing an inverse (undo engine internal). */
    void removeClipRaw(const std::string& trackId, const std::string& clipId)
    {
        withTrack(trackId, [&](Branch* track, YTransaction* txn) {
            Branch* clips = YrsDoc::childMap(track, txn, "clips");
            if (clips) ymap_remove(clips, txn, clipId.c_str());
        });
    }

    /** Re-insert a clip from a plain-data snapshot (structural undo restore). */
    void insertClipVar(const std::string& trackId, const juce::var& clip)
    {
        withTrack(trackId, [&](Branch* track, YTransaction* txn) {
            Branch* clips = YrsDoc::childMap(track, txn, "clips");
            insertClipIntoBranch(clips, txn, clip);
        });
    }

    /** FieldEdit.clipId sentinel: the edit targets a track-top-level key
        (name/color/ord) rather than the mixer map or a clip. */
    static constexpr const char* kTrackScope = "__track__";
    /** FieldEdit.clipId prefix: "__send__:<returnId>" targets a send entry. */
    static inline const std::string kSendScopePrefix = "__send__:";
    /** FieldEdit.clipId prefix: "__note__:<clipId>:<noteId>" targets a note. */
    static inline const std::string kNoteScopePrefix = "__note__:";

    /** Track-level, mixer-level, send-level, or clip-level raw field write
        (undo engine). */
    void setFieldRaw(const FieldEdit& f, const juce::var& value)
    {
        if (f.clipId.rfind(kNoteScopePrefix, 0) == 0)
        {
            const auto rest = f.clipId.substr(kNoteScopePrefix.size());
            const auto colon = rest.find(':');
            if (colon == std::string::npos) return;
            const std::string clipId = rest.substr(0, colon);
            const std::string noteId = rest.substr(colon + 1);
            withClipBranch(f.trackId, clipId, [&](Branch* clip, YTransaction* txn) {
                Branch* midi = YrsDoc::childMap(clip, txn, "midi");
                if (Branch* note = midi ? YrsDoc::childMap(midi, txn, noteId.c_str()) : nullptr)
                {
                    YInput in = varToInput(value);
                    ymap_insert(note, txn, f.key.c_str(), &in);
                }
            });
            return;
        }
        if (f.clipId.rfind(kSendScopePrefix, 0) == 0)
        {
            const std::string returnId = f.clipId.substr(kSendScopePrefix.size());
            withTrack(f.trackId, [&](Branch* track, YTransaction* txn) {
                Branch* sends = YrsDoc::childMap(track, txn, "sends");
                if (Branch* send = sends ? YrsDoc::childMap(sends, txn, returnId.c_str()) : nullptr)
                {
                    YInput in = varToInput(value);
                    ymap_insert(send, txn, f.key.c_str(), &in);
                }
            });
            return;
        }
        if (f.clipId == kTrackScope)
        {
            withTrack(f.trackId, [&](Branch* track, YTransaction* txn) {
                YInput in = varToInput(value);
                ymap_insert(track, txn, f.key.c_str(), &in);
            });
        }
        else if (f.clipId.empty())
        {
            withTrack(f.trackId, [&](Branch* track, YTransaction* txn) {
                Branch* mixer = YrsDoc::childMap(track, txn, "mixer");
                YInput in = varToInput(value);
                if (mixer) ymap_insert(mixer, txn, f.key.c_str(), &in);
            });
        }
        else
        {
            YInput in = varToInput(value);
            setClipInput(f.trackId, f.clipId, f.key.c_str(), in);
        }
    }

    juce::var readField(const FieldEdit& f) const
    {
        if (f.clipId.rfind(kNoteScopePrefix, 0) == 0)
        {
            const auto rest = f.clipId.substr(kNoteScopePrefix.size());
            const auto colon = rest.find(':');
            if (colon == std::string::npos) return {};
            return noteVar(f.trackId, rest.substr(0, colon), rest.substr(colon + 1))
                .getProperty(f.key.c_str(), juce::var());
        }
        if (f.clipId.rfind(kSendScopePrefix, 0) == 0)
            return trackVar(f.trackId).getProperty("sends", juce::var())
                .getProperty(juce::Identifier(f.clipId.substr(kSendScopePrefix.size())), juce::var())
                .getProperty(f.key.c_str(), juce::var());
        if (f.clipId == kTrackScope)
            return trackVar(f.trackId).getProperty(f.key.c_str(), juce::var());
        return f.clipId.empty()
            ? mixerVar(f.trackId).getProperty(f.key.c_str(), juce::var())
            : clipVar(f.trackId, f.clipId).getProperty(f.key.c_str(), juce::var());
    }

    /** CRDT doc -> plain model for the snapshot Compiler. Message thread. */
    engine::ProjectModel toModel() const
    {
        engine::ProjectModel model;
        Branch* project = const_cast<ProjectDoc*>(this)->doc_.rootMap("project");
        YTransaction* txn = doc_.readTxn();

        const auto settings = juce::JSON::parse(YrsDoc::jsonAt(project, txn, "settings"));
        if (settings.isObject())
        {
            model.sampleRate = (double) settings.getProperty("sampleRate", 48000.0);
            model.masterGainDb = (float) (double) settings.getProperty("masterGain", 0.0);
            // loop region is project state (shared; the engine wraps on it)
            model.loopEnabled = (double) settings.getProperty("loopEnabled", 0.0) != 0.0;
            model.loopStart = (int64_t) (double) settings.getProperty("loopStart", 0.0);
            model.loopEnd = (int64_t) (double) settings.getProperty("loopEnd", 0.0);
        }

        const auto tracks = juce::JSON::parse(YrsDoc::jsonAt(project, txn, "tracks"));
        YrsDoc::closeTxn(txn);

        if (auto* trackObj = tracks.getDynamicObject())
        {
            for (const auto& tp : trackObj->getProperties())
            {
                const juce::var& t = tp.value;
                engine::TrackModel tm;
                tm.id = t.getProperty("id", "").toString().toStdString();
                tm.ord = (double) t.getProperty("ord", 0.0);
                tm.name = t.getProperty("name", "").toString().toStdString();
                tm.colorHex = t.getProperty("color", "").toString().toStdString();
                const auto type = t.getProperty("type", "audio").toString();
                tm.kind = type == "bus" ? engine::TrackKind::Bus
                        : type == "return" ? engine::TrackKind::Return
                        : type == "instrument" ? engine::TrackKind::Instrument
                                               : engine::TrackKind::Audio;
                tm.output = t.getProperty("output", "").toString().toStdString();
                if (auto* sendsObj = t.getProperty("sends", juce::var()).getDynamicObject())
                    for (const auto& sp : sendsObj->getProperties())
                    {
                        const auto lvl = sp.value.getProperty("level", juce::var());
                        if (!lvl.isDouble() && !lvl.isInt() && !lvl.isInt64())
                            continue; // nulled level = removed via undo
                        engine::SendModel send;
                        send.returnId = sp.name.toString().toStdString();
                        send.levelDb = (float) (double) sp.value.getProperty("level", 0.0);
                        send.preFader = (bool) sp.value.getProperty("pre", false);
                        tm.sends.push_back(std::move(send));
                    }
                std::sort(tm.sends.begin(), tm.sends.end(),
                          [](const engine::SendModel& a, const engine::SendModel& b) {
                              return a.returnId < b.returnId;
                          });
                const juce::var mixer = t.getProperty("mixer", juce::var());
                tm.gainDb = (float) (double) mixer.getProperty("gain", 0.0);
                tm.pan = (float) (double) mixer.getProperty("pan", 0.0);
                tm.mute = (bool) mixer.getProperty("mute", false);
                tm.solo = (bool) mixer.getProperty("solo", false);

                if (auto* clipObj = t.getProperty("clips", juce::var()).getDynamicObject())
                {
                    for (const auto& cp : clipObj->getProperties())
                    {
                        const juce::var& c = cp.value;
                        engine::ClipModel cm;
                        cm.id = c.getProperty("id", "").toString().toStdString();
                        cm.assetRef = c.getProperty("assetRef", "").toString().toStdString();
                        cm.start = (int64_t) c.getProperty("start", 0);
                        cm.offset = (int64_t) c.getProperty("offset", 0);
                        cm.length = (int64_t) c.getProperty("length", 0);
                        cm.gainDb = (float) (double) c.getProperty("gain", 0.0);
                        cm.fadeInSamples = (int64_t) c.getProperty("fadeIn", 0);
                        cm.fadeOutSamples = (int64_t) c.getProperty("fadeOut", 0);
                        // U5: MIDI clip = has a "midi" map of notes
                        if (auto* midiObj = c.getProperty("midi", juce::var()).getDynamicObject())
                        {
                            cm.isMidi = true;
                            for (const auto& np : midiObj->getProperties())
                            {
                                const juce::var& n = np.value;
                                const auto pitch = n.getProperty("pitch", juce::var());
                                if (!pitch.isDouble() && !pitch.isInt() && !pitch.isInt64())
                                    continue; // nulled by undo = removed
                                engine::NoteModel nm;
                                nm.id = n.getProperty("id", "").toString().toStdString();
                                nm.pitch = (int) (double) pitch;
                                nm.start = (int64_t) (double) n.getProperty("start", 0.0);
                                nm.length = (int64_t) (double) n.getProperty("length", 0.0);
                                nm.velocity = (int) (double) n.getProperty("vel", 100.0);
                                cm.notes.push_back(std::move(nm));
                            }
                            std::sort(cm.notes.begin(), cm.notes.end(),
                                      [](const engine::NoteModel& a, const engine::NoteModel& b) {
                                          return a.start != b.start ? a.start < b.start
                                                                    : a.id < b.id;
                                      });
                        }
                        tm.clips.push_back(std::move(cm));
                    }
                }
                if (auto* chainObj = t.getProperty("chain", juce::var()).getDynamicObject())
                {
                    for (const auto& sp : chainObj->getProperties())
                    {
                        const juce::var& s = sp.value;
                        engine::PluginSlotModel sm;
                        sm.id = s.getProperty("id", "").toString().toStdString();
                        sm.ord = (double) s.getProperty("ord", 0.0);
                        const auto ident = juce::JSON::parse(s.getProperty("ident", "{}").toString());
                        sm.name = ident.getProperty("name", "").toString().toStdString();
                        sm.ownerUserId = s.getProperty("ownerUserId", "").toString().toStdString();
                        if (auto* paramsObj = s.getProperty("params", juce::var()).getDynamicObject())
                            for (const auto& pp : paramsObj->getProperties())
                                sm.params[pp.name.toString().getIntValue()] = (double) pp.value;
                        const juce::var blob = s.getProperty("stateBlob", juce::var());
                        sm.blobRef = blob.getProperty("assetRef", "").toString().toStdString();
                        sm.blobVersion = (int64_t) blob.getProperty("version", 0);
                        tm.chain.push_back(std::move(sm));
                    }
                }
                const juce::var fr = t.getProperty("freeze", juce::var());
                if (fr.isObject())
                {
                    tm.freeze.stemRef = fr.getProperty("stemRef", "").toString().toStdString();
                    tm.freeze.stemStart = (int64_t) fr.getProperty("stemStart", 0);
                    tm.freeze.stemLength = (int64_t) fr.getProperty("stemLength", 0);
                    tm.freeze.fromOrd = (double) fr.getProperty("fromOrd", 0.0);
                    tm.freeze.version = (int64_t) fr.getProperty("version", 0);
                    tm.freeze.manual = (bool) fr.getProperty("manual", false);
                }
                model.tracks.push_back(std::move(tm));
            }
        }

        // Deterministic ordering. The map JSON above iterates a yrs HashMap,
        // whose order legitimately varies BETWEEN READS — without this sort
        // the UI's track rows reshuffle on every recompile (the "jumping
        // tracks" bug). Same comparators the Compiler uses.
        std::sort(model.tracks.begin(), model.tracks.end(),
                  [](const engine::TrackModel& a, const engine::TrackModel& b) {
                      return a.ord != b.ord ? a.ord < b.ord : a.id < b.id;
                  });
        for (auto& t : model.tracks)
        {
            std::sort(t.clips.begin(), t.clips.end(),
                      [](const engine::ClipModel& a, const engine::ClipModel& b) {
                          return a.start != b.start ? a.start < b.start : a.id < b.id;
                      });
            std::sort(t.chain.begin(), t.chain.end(),
                      [](const engine::PluginSlotModel& a, const engine::PluginSlotModel& b) {
                          return a.ord != b.ord ? a.ord < b.ord : a.id < b.id;
                      });
        }
        return model;
    }

    /** Canonical (key-sorted) JSON of the whole project — convergence checks. */
    std::string canonicalJson() const
    {
        Branch* project = const_cast<ProjectDoc*>(this)->doc_.rootMap("project");
        YTransaction* txn = doc_.readTxn();
        juce::var v = juce::JSON::parse(juce::String("{\"settings\":" + YrsDoc::jsonAt(project, txn, "settings")
                                        + ",\"tracks\":" + YrsDoc::jsonAt(project, txn, "tracks") + "}"));
        YrsDoc::closeTxn(txn);
        return canonicalize(v).toStdString();
    }

private:
    static constexpr const char* key_offset = "offset";

    /** Flat plain-data var -> YInput scalar (clip fields are never nested). */
    static YInput varToInput(const juce::var& v)
    {
        if (v.isString()) return yinput_string(v.toString().toRawUTF8());
        if (v.isDouble() || v.isInt() || v.isInt64()) return yinput_float((double) v);
        if (v.isBool()) return yinput_bool((bool) v ? 1 : 0);
        return yinput_null();
    }

    /** Insert a clip object (flat var) into an open clips branch/txn.
        NOTE: string YInputs reference temporaries; keep them alive until
        ymap_insert copies — hence the local storage vectors. */
    /** Storage keeping every level of a nested YInput tree alive until
        ymap_insert copies (YInput arrays reference their children). */
    struct InputStore
    {
        std::deque<std::vector<std::string>> keyStores, strStores;
        std::deque<std::vector<const char*>> keyPtrs;
        std::deque<std::vector<YInput>> valStores;
    };

    /** var object (flat values + one-level nested objects, e.g. a MIDI
        clip's "midi" map of flat notes) -> YInput map. */
    static YInput buildMapInput(const juce::var& v, InputStore& store)
    {
        auto* obj = v.getDynamicObject();
        const auto& props = obj->getProperties();
        auto& keyStore = store.keyStores.emplace_back();
        auto& strStore = store.strStores.emplace_back();
        for (const auto& p : props)
        {
            keyStore.push_back(p.name.toString().toStdString());
            strStore.push_back(p.value.isString() ? p.value.toString().toStdString() : "");
        }
        auto& keys = store.keyPtrs.emplace_back();
        auto& vals = store.valStores.emplace_back();
        for (int i = 0; i < props.size(); ++i)
        {
            keys.push_back(keyStore[(size_t) i].c_str());
            const juce::var& pv = props.getValueAt(i);
            if (pv.isString()) vals.push_back(yinput_string(strStore[(size_t) i].c_str()));
            else if (pv.getDynamicObject() != nullptr) vals.push_back(buildMapInput(pv, store));
            else vals.push_back(varToInput(pv));
        }
        return yinput_ymap((char**) keys.data(), vals.data(), (uint32_t) keys.size());
    }

    static void insertClipIntoBranch(Branch* clips, YTransaction* txn, const juce::var& clip)
    {
        if (clips == nullptr || clip.getDynamicObject() == nullptr) return;
        InputStore store;
        YInput in = buildMapInput(clip, store);
        const std::string id = clip.getProperty("id", "").toString().toStdString();
        ymap_insert(clips, txn, id.c_str(), &in);
    }

    void withTrack(const std::string& trackId,
                   const std::function<void(Branch*, YTransaction*)>& fn)
    {
        Branch* project = doc_.rootMap("project");
        doc_.transact(origin_, [&](YTransaction* txn) {
            Branch* tracks = YrsDoc::childMap(project, txn, "tracks");
            if (Branch* track = YrsDoc::childMap(tracks, txn, trackId.c_str()))
                fn(track, txn);
        });
    }

    void withClipBranch(const std::string& trackId, const std::string& clipId,
                        const std::function<void(Branch*, YTransaction*)>& fn)
    {
        withTrack(trackId, [&](Branch* track, YTransaction* txn) {
            Branch* clips = YrsDoc::childMap(track, txn, "clips");
            if (Branch* clip = clips ? YrsDoc::childMap(clips, txn, clipId.c_str()) : nullptr)
                fn(clip, txn);
        });
    }

    void withSlot(const std::string& trackId, const std::string& slotId,
                  const std::function<void(Branch*, YTransaction*)>& fn)
    {
        withTrack(trackId, [&](Branch* track, YTransaction* txn) {
            Branch* chain = YrsDoc::childMap(track, txn, "chain");
            if (Branch* slot = chain ? YrsDoc::childMap(chain, txn, slotId.c_str()) : nullptr)
                fn(slot, txn);
        });
    }

    void setClipInput(const std::string& trackId, const std::string& clipId,
                      const char* key, YInput& in)
    {
        withTrack(trackId, [&](Branch* track, YTransaction* txn) {
            Branch* clips = YrsDoc::childMap(track, txn, "clips");
            if (Branch* clip = YrsDoc::childMap(clips, txn, clipId.c_str()))
                ymap_insert(clip, txn, key, &in);
        });
    }

    static juce::String canonicalize(const juce::var& v)
    {
        if (auto* obj = v.getDynamicObject())
        {
            juce::StringArray keys;
            for (const auto& p : obj->getProperties()) keys.add(p.name.toString());
            keys.sort(false);
            juce::String out = "{";
            for (int i = 0; i < keys.size(); ++i)
                out << (i ? "," : "") << juce::JSON::toString(juce::var(keys[i]), true)
                    << ":" << canonicalize(obj->getProperty(keys[i]));
            return out + "}";
        }
        if (auto* arr = v.getArray())
        {
            juce::String out = "[";
            for (int i = 0; i < arr->size(); ++i)
                out << (i ? "," : "") << canonicalize((*arr)[i]);
            return out + "]";
        }
        return juce::JSON::toString(v, true);
    }

    YrsDoc doc_;
    std::string userId_;
    std::string origin_;
};

} // namespace daw::crdt
