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

    void addClip(const std::string& trackId, const std::string& id,
                 const std::string& assetRef, int64_t start, int64_t length,
                 double gainDb = 0.0)
    {
        withTrack(trackId, [&](Branch* track, YTransaction* txn) {
            Branch* clips = YrsDoc::childMap(track, txn, "clips");
            const char* keys[] = { "id", "assetRef", "start", "offset",
                                   "length", "gain", "fadeIn", "fadeOut" };
            YInput vals[] = {
                yinput_string(id.c_str()),
                assetRef.empty() ? yinput_null() : yinput_string(assetRef.c_str()),
                yinput_float((double) start), yinput_float(0), yinput_float((double) length),
                yinput_float(gainDb), yinput_float(0), yinput_float(0),
            };
            YInput clip = yinput_ymap((char**) keys, vals, 8);
            ymap_insert(clips, txn, id.c_str(), &clip);
        });
    }

    /** Field-level LWW updates — move/trim/gain gestures land here. */
    void setClipField(const std::string& trackId, const std::string& clipId,
                      const char* key, int64_t value)
    {
        YInput in = yinput_float((double) value); // JS-number wire semantics
        setClipInput(trackId, clipId, key, in);
    }
    void setClipField(const std::string& trackId, const std::string& clipId,
                      const char* key, double value)
    {
        YInput in = yinput_float(value);
        setClipInput(trackId, clipId, key, in);
    }

    void removeClip(const std::string& trackId, const std::string& clipId)
    {
        withTrack(trackId, [&](Branch* track, YTransaction* txn) {
            Branch* clips = YrsDoc::childMap(track, txn, "clips");
            ymap_remove(clips, txn, clipId.c_str());
        });
    }

    void setMixer(const std::string& trackId, double gainDb, double pan)
    {
        withTrack(trackId, [&](Branch* track, YTransaction* txn) {
            Branch* mixer = YrsDoc::childMap(track, txn, "mixer");
            YInput g = yinput_float(gainDb), p = yinput_float(pan);
            ymap_insert(mixer, txn, "gain", &g);
            ymap_insert(mixer, txn, "pan", &p);
        });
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
