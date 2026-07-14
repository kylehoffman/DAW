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

    void addTrack(const std::string& id, const std::string& name, double ord)
    {
        Branch* project = doc_.rootMap("project");
        doc_.transact(origin_, [&](YTransaction* txn) {
            Branch* tracks = YrsDoc::childMap(project, txn, "tracks");

            const char* mixerKeys[] = { "gain", "pan" };
            YInput mixerVals[] = { yinput_float(0.0), yinput_float(0.0) };

            const char* trackKeys[] = { "id", "name", "type", "ord", "clips", "chain", "mixer" };
            YInput trackVals[] = {
                yinput_string(id.c_str()), yinput_string(name.c_str()),
                yinput_string("audio"), yinput_float(ord),
                yinput_ymap(nullptr, nullptr, 0), // clips
                yinput_ymap(nullptr, nullptr, 0), // chain
                yinput_ymap((char**) mixerKeys, mixerVals, 2),
            };
            YInput track = yinput_ymap((char**) trackKeys, trackVals, 7);
            ymap_insert(tracks, txn, id.c_str(), &track);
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

    /** Track-level or clip-level raw field write (undo engine). */
    void setFieldRaw(const FieldEdit& f, const juce::var& value)
    {
        if (f.clipId.empty())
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
            model.sampleRate = (double) settings.getProperty("sampleRate", 48000.0);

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
                const juce::var mixer = t.getProperty("mixer", juce::var());
                tm.gainDb = (float) (double) mixer.getProperty("gain", 0.0);
                tm.pan = (float) (double) mixer.getProperty("pan", 0.0);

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
                        tm.clips.push_back(std::move(cm));
                    }
                }
                model.tracks.push_back(std::move(tm));
            }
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
    static void insertClipIntoBranch(Branch* clips, YTransaction* txn, const juce::var& clip)
    {
        auto* obj = clip.getDynamicObject();
        if (clips == nullptr || obj == nullptr) return;

        std::vector<std::string> keyStore, strStore;
        const auto& props = obj->getProperties();
        keyStore.reserve((size_t) props.size());
        strStore.reserve((size_t) props.size());
        for (const auto& p : props)
        {
            keyStore.push_back(p.name.toString().toStdString());
            strStore.push_back(p.value.isString() ? p.value.toString().toStdString() : "");
        }
        std::vector<const char*> keys;
        std::vector<YInput> vals;
        for (int i = 0; i < props.size(); ++i)
        {
            keys.push_back(keyStore[(size_t) i].c_str());
            const juce::var& v = props.getValueAt(i);
            if (v.isString()) vals.push_back(yinput_string(strStore[(size_t) i].c_str()));
            else vals.push_back(varToInput(v));
        }
        YInput in = yinput_ymap((char**) keys.data(), vals.data(), (uint32_t) keys.size());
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
