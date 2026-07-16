// Selective-inverse records (C2 undo contract, PLAN.md §7.3).
//
// Every ProjectDoc mutation returns an EditRecord: plain-data before/after
// values and clip snapshots captured AT OP TIME, deliberately independent of
// CRDT internals. P0-S scenarios 10/10b proved Yjs undo-of-delete loses keys
// a peer concurrently overwrote (gc:true and gc:false alike), so structural
// undo NEVER relies on Y.UndoManager — it re-applies these snapshots as
// ordinary new ops.
//
// One uniform shape covers every op type:
//   move/trim/fade/slip/mixer  -> fields[]
//   add clip                   -> added[]
//   remove clip                -> removed[]
//   split                      -> removed[original] + added[left, right]
//   join                       -> removed[left, right] + added[joined]
// Undo = revert fields (skip if a peer overwrote since), remove `added`,
// restore `removed`. Redo is the mirror image.
#pragma once

#include <juce_core/juce_core.h>
#include <string>
#include <vector>

namespace daw::crdt
{

struct FieldEdit
{
    std::string trackId;
    std::string clipId;   // empty = track-level (mixer) field
    std::string key;      // "start", "length", "offset", "gain", "pan", "fadeIn", ...
    juce::var before, after;
};

struct ClipSnapshot
{
    std::string trackId;
    juce::var clip;       // full plain-data clip object (id, assetRef, start, ...)

    std::string clipId() const { return clip.getProperty("id", "").toString().toStdString(); }
};

/** U5: note-level structural snapshot (plain data at op time). */
struct NoteSnapshot
{
    std::string trackId, clipId;
    juce::var note; // flat {id, pitch, start, length, vel}

    std::string noteId() const { return note.getProperty("id", "").toString().toStdString(); }
};

struct EditRecord
{
    std::string label;    // "move clip", "split clip", ... (menu display)
    std::vector<FieldEdit> fields;
    std::vector<ClipSnapshot> added;    // undo removes these
    std::vector<ClipSnapshot> removed;  // undo restores these
    // whole-track structural ops: full plain-data track subtrees at op time
    std::vector<juce::var> removedTracks; // undo restores these
    // U5 note structural ops
    std::vector<NoteSnapshot> addedNotes;   // undo removes these
    std::vector<NoteSnapshot> removedNotes; // undo restores these

    bool empty() const
    {
        return fields.empty() && added.empty() && removed.empty()
               && removedTracks.empty() && addedNotes.empty() && removedNotes.empty();
    }
};

/** Outcome of applying an undo/redo; skips are surfaced, never silent. */
struct UndoReport
{
    int applied = 0;
    // fields skipped because a peer overwrote the value since (safe no-op)
    std::vector<std::string> skippedFields;
    // structural skips: restore target track gone, or clip id already absent
    std::vector<std::string> skippedStructural;
    // §7.3: inverse collided with a lock another user now holds — surfaced,
    // never forced. objectId -> holder
    std::vector<std::pair<std::string, std::string>> lockCollisions;
};

} // namespace daw::crdt
