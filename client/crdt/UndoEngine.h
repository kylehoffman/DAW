// Per-user undo (PLAN.md §7.3, C2 undo contract): Google-Docs semantics.
// Cmd+Z steps back through YOUR gestures only; peers' interleaved edits are
// untouched. Every ProjectDoc mutation returns an EditRecord (plain-data
// selective inverse captured at op time); this engine stores them grouped by
// gesture and re-applies them as ordinary new ops — never via CRDT history.
//
// Conflict policy on undo/redo of a field: apply only if the field still has
// the value this edit left it with. If a peer overwrote it since, skip that
// field as a safe no-op and surface it (UndoReport) — mirroring the P0-S
// finding that blind undo of an overwritten field would clobber the peer.
// Structural restores skip if the clip id already exists / target vanished.
#pragma once

#include "ProjectDoc.h"
#include <deque>

namespace daw::crdt
{

class UndoEngine
{
public:
    explicit UndoEngine(ProjectDoc& doc, size_t maxDepth = 512)
        : doc_(doc), maxDepth_(maxDepth) {}

    /** §7.3: when an inverse touches an object a peer currently holds a
        lock on, it is skipped and surfaced (UndoReport.lockCollisions) —
        never forced through the lock. Returns the holder, or empty. */
    std::function<std::string(const std::string& objectId)> lockHolder;

    /** Group subsequent record() calls into one undo step (a drag gesture).
        Field edits to the same target coalesce: first `before` is kept,
        `after` tracks the latest value. */
    void beginGesture()
    {
        endGesture();
        gestureOpen_ = true;
    }

    /** Seal the open gesture into one undo step. Returns a copy of the
        sealed record (empty if nothing was recorded) — offline staging keeps
        it for possible revert at reconnect time. */
    EditRecord endGesture()
    {
        EditRecord sealed;
        if (gestureOpen_ && !pending_.empty())
        {
            sealed = pending_;
            push(std::move(pending_));
        }
        pending_ = {};
        gestureOpen_ = false;
        return sealed;
    }

    /** Revert an arbitrary record as ordinary new ops (offline-staging
        conflict path: your staged edit lost to a peer's lock). */
    UndoReport applyInverseOf(const EditRecord& rec)
    {
        UndoReport report;
        applyInverse(rec, report);
        return report;
    }

    /** Abort the open gesture and revert its edits (lock denial mid-drag).
        The revert applies inverses as ordinary ops — peers see the rollback. */
    UndoReport cancelGesture()
    {
        UndoReport report;
        if (gestureOpen_ && !pending_.empty())
            applyInverse(pending_, report);
        pending_ = {};
        gestureOpen_ = false;
        return report;
    }

    void record(EditRecord rec)
    {
        if (rec.empty()) return;
        redoStack_.clear(); // a new edit invalidates the redo branch
        if (!gestureOpen_)
        {
            push(std::move(rec));
            return;
        }
        // coalesce into the open gesture
        if (pending_.label.empty()) pending_.label = rec.label;
        for (auto& f : rec.fields)
        {
            auto match = std::find_if(pending_.fields.begin(), pending_.fields.end(),
                [&](const FieldEdit& e) {
                    return e.trackId == f.trackId && e.clipId == f.clipId && e.key == f.key;
                });
            if (match != pending_.fields.end()) match->after = f.after; // keep first before
            else pending_.fields.push_back(std::move(f));
        }
        for (auto& s : rec.added) pending_.added.push_back(std::move(s));
        for (auto& s : rec.removed) pending_.removed.push_back(std::move(s));
    }

    bool canUndo() const { return !undoStack_.empty(); }
    bool canRedo() const { return !redoStack_.empty(); }

    UndoReport undo()
    {
        endGesture();
        UndoReport report;
        if (undoStack_.empty()) return report;
        EditRecord rec = std::move(undoStack_.back());
        undoStack_.pop_back();
        applyInverse(rec, report);
        redoStack_.push_back(std::move(rec));
        return report;
    }

    UndoReport redo()
    {
        UndoReport report;
        if (redoStack_.empty()) return report;
        EditRecord rec = std::move(redoStack_.back());
        redoStack_.pop_back();
        applyForward(rec, report);
        undoStack_.push_back(std::move(rec));
        return report;
    }

private:
    void push(EditRecord rec)
    {
        undoStack_.push_back(std::move(rec));
        if (undoStack_.size() > maxDepth_) undoStack_.pop_front();
    }

    /** Undo: remove what the op added, restore what it removed, revert fields. */
    void applyInverse(const EditRecord& rec, UndoReport& report)
    {
        for (auto it = rec.added.rbegin(); it != rec.added.rend(); ++it)
        {
            if (const auto h = holderOf(it->clipId()); !h.empty())
                report.lockCollisions.push_back({ it->clipId(), h });
            else if (doc_.clipVar(it->trackId, it->clipId()).isObject())
            {
                doc_.removeClipRaw(it->trackId, it->clipId());
                ++report.applied;
            }
            else report.skippedStructural.push_back(it->clipId() + " (already gone)");
        }
        for (auto it = rec.removed.rbegin(); it != rec.removed.rend(); ++it)
        {
            if (const auto h = holderOf(it->clipId()); !h.empty())
                report.lockCollisions.push_back({ it->clipId(), h });
            else if (!doc_.clipVar(it->trackId, it->clipId()).isObject())
            {
                doc_.insertClipVar(it->trackId, it->clip);
                ++report.applied;
            }
            else report.skippedStructural.push_back(it->clipId() + " (id exists)");
        }
        for (auto it = rec.addedNotes.rbegin(); it != rec.addedNotes.rend(); ++it)
        {
            if (const auto h = holderOf(it->clipId); !h.empty())
                report.lockCollisions.push_back({ it->clipId, h });
            else if (doc_.noteVar(it->trackId, it->clipId, it->noteId()).isObject())
            {
                doc_.removeNoteRaw(it->trackId, it->clipId, it->noteId());
                ++report.applied;
            }
            else report.skippedStructural.push_back(it->noteId() + " (note already gone)");
        }
        for (auto it = rec.removedNotes.rbegin(); it != rec.removedNotes.rend(); ++it)
        {
            if (const auto h = holderOf(it->clipId); !h.empty())
                report.lockCollisions.push_back({ it->clipId, h });
            else if (!doc_.noteVar(it->trackId, it->clipId, it->noteId()).isObject())
            {
                doc_.insertNoteVar(it->trackId, it->clipId, it->note);
                ++report.applied;
            }
            else report.skippedStructural.push_back(it->noteId() + " (note id exists)");
        }
        for (auto it = rec.fields.rbegin(); it != rec.fields.rend(); ++it)
            revertField(*it, /*toBefore=*/true, report);
        for (const auto& t : rec.removedTracks)
        {
            const std::string id = t.getProperty("id", "").toString().toStdString();
            if (!doc_.trackVar(id).isObject())
            {
                doc_.restoreTrackVar(t);
                ++report.applied;
            }
            else report.skippedStructural.push_back(id + " (track id exists)");
        }
    }

    /** Redo: the mirror image, in forward order. */
    void applyForward(const EditRecord& rec, UndoReport& report)
    {
        for (const auto& s : rec.removed)
        {
            if (const auto h = holderOf(s.clipId()); !h.empty())
                report.lockCollisions.push_back({ s.clipId(), h });
            else if (doc_.clipVar(s.trackId, s.clipId()).isObject())
            {
                doc_.removeClipRaw(s.trackId, s.clipId());
                ++report.applied;
            }
            else report.skippedStructural.push_back(s.clipId() + " (already gone)");
        }
        for (const auto& s : rec.added)
        {
            if (const auto h = holderOf(s.clipId()); !h.empty())
                report.lockCollisions.push_back({ s.clipId(), h });
            else if (!doc_.clipVar(s.trackId, s.clipId()).isObject())
            {
                doc_.insertClipVar(s.trackId, s.clip);
                ++report.applied;
            }
            else report.skippedStructural.push_back(s.clipId() + " (id exists)");
        }
        for (const auto& s : rec.removedNotes) // redo of a note delete
        {
            if (doc_.noteVar(s.trackId, s.clipId, s.noteId()).isObject())
            {
                doc_.removeNoteRaw(s.trackId, s.clipId, s.noteId());
                ++report.applied;
            }
        }
        for (const auto& s : rec.addedNotes) // redo of a note add
        {
            if (!doc_.noteVar(s.trackId, s.clipId, s.noteId()).isObject())
            {
                doc_.insertNoteVar(s.trackId, s.clipId, s.note);
                ++report.applied;
            }
        }
        for (const auto& f : rec.fields)
            revertField(f, /*toBefore=*/false, report);
        for (const auto& t : rec.removedTracks) // redo of a track delete
        {
            const std::string id = t.getProperty("id", "").toString().toStdString();
            if (doc_.trackVar(id).isObject())
            {
                doc_.removeTrackRaw(id);
                ++report.applied;
            }
            else report.skippedStructural.push_back(id + " (track already gone)");
        }
    }

    void revertField(const FieldEdit& f, bool toBefore, UndoReport& report)
    {
        const std::string objectId = f.clipId.empty() ? f.trackId : f.clipId;
        if (const auto holder = holderOf(objectId); !holder.empty())
        {
            report.lockCollisions.push_back({ objectId, holder });
            return;
        }
        const juce::var expected = toBefore ? f.after : f.before;
        const juce::var target = toBefore ? f.before : f.after;
        const juce::var current = doc_.readField(f);
        if (current == expected)
        {
            doc_.setFieldRaw(f, target);
            ++report.applied;
        }
        else // a peer overwrote this field since: safe no-op, surfaced
            report.skippedFields.push_back(f.key + "@" + objectId);
    }

    std::string holderOf(const std::string& objectId) const
    {
        return lockHolder ? lockHolder(objectId) : std::string();
    }

    ProjectDoc& doc_;
    size_t maxDepth_;
    std::deque<EditRecord> undoStack_, redoStack_;
    EditRecord pending_;
    bool gestureOpen_ = false;
};

} // namespace daw::crdt
