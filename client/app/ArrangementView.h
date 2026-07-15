// Minimal P1 arrangement editor: track rows, draggable clip blocks, a
// playhead, and peer presence cursors. Drop a .wav on a row to add a clip.
#pragma once

#include "AppState.h"
#include <juce_gui_basics/juce_gui_basics.h>

namespace daw::app
{

class ArrangementView : public juce::Component,
                        public juce::FileDragAndDropTarget,
                        private juce::Timer
{
public:
    static constexpr int kTrackHeight = 64;
    static constexpr int kHeaderWidth = 140;

    std::function<void(const std::string&)> onTrackSelected; // header click

    explicit ArrangementView(AppState& s) : state(s)
    {
        startTimerHz(30); // playhead animation
    }

    void paint(juce::Graphics& g) override
    {
        g.fillAll(juce::Colour(0xff1d2126));

        int y = 0;
        for (const auto& t : state.model.tracks)
        {
            const juce::Rectangle<int> row(0, y, getWidth(), kTrackHeight);
            g.setColour(juce::Colour(0xff272c33));
            g.fillRect(row.withTrimmedBottom(1));

            const bool selected = state.selectedTrack() == t.id;
            g.setColour(selected ? juce::Colour(0xff3d4a5c) : juce::Colour(0xff323942));
            g.fillRect(0, y, kHeaderWidth, kTrackHeight - 1);
            if (selected) // unmistakable: brighter header + accent edge
            {
                g.setColour(juce::Colour(0xff5a8fd6));
                g.fillRect(0, y, 3, kTrackHeight - 1);
            }
            g.setColour(juce::Colours::white.withAlpha(selected ? 1.0f : 0.85f));
            g.setFont(13.0f);
            g.drawText(t.id, 10, y, kHeaderWidth - 44, kTrackHeight, juce::Justification::centredLeft);

            // §4.4 per-track monitor chip: lit while this track's chain hears
            // the live input
            const auto m = monitorChipRect(y);
            const bool monitored = state.monitoredTrack() == t.id;
            g.setColour(monitored ? juce::Colour(0xffd08a2b) : juce::Colour(0xff454d57));
            g.fillRoundedRectangle(m.toFloat(), 3.0f);
            g.setColour(monitored ? juce::Colours::black : juce::Colours::white.withAlpha(0.75f));
            g.setFont(juce::FontOptions(11.0f, juce::Font::bold));
            g.drawText("M", m, juce::Justification::centred);

            for (const auto& c : t.clips)
            {
                const auto r = clipRect(c, y);
                const bool dragging = draggingClip == c.id;
                const bool placeholder = state.cache.get(c.assetRef) == nullptr;
                g.setColour(placeholder ? juce::Colour(0xff5a5245)
                                        : juce::Colour(dragging ? 0xff5a8fd6 : 0xff3f6ea5));
                g.fillRoundedRectangle(r.toFloat(), 4.0f);

                // peer lock badge: holder-colored border (C2 lock UX)
                if (state.session.isLockedByPeer(c.id))
                {
                    g.setColour(holderColour(state.session.locks().at(c.id)));
                    g.drawRoundedRectangle(r.toFloat().reduced(1.0f), 4.0f, 2.0f);
                }
                g.setColour(juce::Colours::white.withAlpha(0.8f));
                g.setFont(11.0f);
                g.drawText(placeholder ? c.id + " (no asset)" : c.id,
                           r.reduced(6, 2), juce::Justification::topLeft);
            }
            y += kTrackHeight;
        }

        // peer presence cursors
        for (const auto& [userId, peer] : state.session.peers())
        {
            const auto cursor = peer.lastMessage.getProperty("cursor", juce::var());
            if (!cursor.isObject()) continue;
            const auto trackId = cursor.getProperty("trackId", "").toString().toStdString();
            const auto sample = (int64_t) (double) cursor.getProperty("tick", 0.0);
            const int row = trackRowIndex(trackId);
            if (row < 0) continue;
            const int x = kHeaderWidth + (int) (sample / samplesPerPixel);
            const auto colour = juce::Colour::fromString("ff" + peer.color.substring(1));
            g.setColour(colour);
            g.fillRect(x, row * kTrackHeight, 2, kTrackHeight);
            g.setFont(10.0f);
            g.drawText(userId, x + 4, row * kTrackHeight + 2, 100, 12, juce::Justification::left);
        }

        // playhead
        const int px = kHeaderWidth
                       + (int) (state.engine.transport().position.load() / samplesPerPixel);
        g.setColour(juce::Colours::white);
        g.fillRect(px, 0, 1, getHeight());
    }

    // ---- clip drag ------------------------------------------------------------
    void mouseDown(const juce::MouseEvent& e) override
    {
        draggingClip.clear();
        const int row = e.y / kTrackHeight;
        if (row < 0 || row >= (int) state.model.tracks.size()) return;
        const auto& t = state.model.tracks[(size_t) row];
        if (e.x < kHeaderWidth) // header: menu / monitor chip / select
        {
            if (e.mods.isPopupMenu())
            {
                juce::PopupMenu menu;
                menu.addItem("Delete track", [this, trackId = t.id] {
                    state.removeTrack(trackId);
                });
                menu.showMenuAsync(juce::PopupMenu::Options().withTargetComponent(this));
                return;
            }
            if (monitorChipRect(row * kTrackHeight).contains(e.getPosition()))
            {
                state.toggleMonitor(t.id); // §4.4: exclusive, local-only
                repaint();
                return;
            }
            state.selectTrack(t.id); // record target + visible highlight
            if (onTrackSelected) onTrackSelected(t.id);
            return;
        }
        for (const auto& c : t.clips)
            if (clipRect(c, row * kTrackHeight).contains(e.getPosition()))
            {
                if (e.mods.isPopupMenu()) // clip context menu
                {
                    juce::PopupMenu menu;
                    menu.addItem("Delete clip", [this, tid = t.id, cid = c.id] {
                        state.removeClip(tid, cid); // lock-guarded + undoable
                    });
                    menu.addItem("Copy clip", [this, tid = t.id, cid = c.id] {
                        state.copyClip(tid, cid);
                    });
                    menu.showMenuAsync(juce::PopupMenu::Options().withTargetComponent(this));
                    return;
                }
                if (e.getNumberOfClicks() == 2) // double-click = split at point
                {
                    state.splitClipAt(t.id, c.id, xToSample(e.x));
                    return;
                }
                if (!state.beginClipGesture(t.id, c.id)) // implicit lock (C2)
                    return; // peer holds it: toast shown, no drag
                draggingClip = c.id;
                draggingTrack = t.id;
                dragOriginStart = c.start;
                return;
            }
        if (e.mods.isPopupMenu()) // empty lane: paste here
        {
            juce::PopupMenu menu;
            menu.addItem(1, "Paste clip", state.hasClipboard());
            menu.showMenuAsync(juce::PopupMenu::Options().withTargetComponent(this),
                               [this, tid = t.id, at = xToSample(e.x)](int choice) {
                                   if (choice == 1) state.pasteClip(tid, at);
                               });
            return;
        }
        // click on empty lane: seek + share cursor
        const auto sample = xToSample(e.x);
        state.engine.transport().seek(sample);
        state.sendCursor(t.id, sample);
        repaint();
    }

    void mouseDrag(const juce::MouseEvent& e) override
    {
        if (draggingClip.empty()) return;
        const int64_t newStart = dragOriginStart
                                 + (int64_t) (e.getDistanceFromDragStartX() * samplesPerPixel);
        state.moveClip(draggingTrack, draggingClip, newStart);
        state.sendCursor(draggingTrack, std::max<int64_t>(0, newStart));
    }

    void mouseUp(const juce::MouseEvent&) override
    {
        state.endClipGesture(); // lock release + undo-group seal
        draggingClip.clear();
        repaint();
    }

    // ---- file drop = add clip ---------------------------------------------------
    bool isInterestedInFileDrag(const juce::StringArray& files) override
    {
        for (const auto& f : files)
            if (f.endsWithIgnoreCase(".wav") || f.endsWithIgnoreCase(".aif")
                || f.endsWithIgnoreCase(".aiff") || f.endsWithIgnoreCase(".flac"))
                return true;
        return false;
    }

    void filesDropped(const juce::StringArray& files, int x, int y) override
    {
        const int row = y / kTrackHeight;
        if (row < 0 || row >= (int) state.model.tracks.size()) return;
        state.addClipFromFile(state.model.tracks[(size_t) row].id,
                              juce::File(files[0]), xToSample(x));
    }

private:
    juce::Rectangle<int> clipRect(const engine::ClipModel& c, int rowY) const
    {
        return { kHeaderWidth + (int) (c.start / samplesPerPixel), rowY + 6,
                 std::max(24, (int) (c.length / samplesPerPixel)), kTrackHeight - 13 };
    }

    int trackRowIndex(const std::string& trackId) const
    {
        for (size_t i = 0; i < state.model.tracks.size(); ++i)
            if (state.model.tracks[i].id == trackId) return (int) i;
        return -1;
    }

    int64_t xToSample(int x) const
    {
        return std::max<int64_t>(0, (int64_t) ((x - kHeaderWidth) * samplesPerPixel));
    }

    juce::Rectangle<int> monitorChipRect(int rowY) const
    {
        return { kHeaderWidth - 32, rowY + (kTrackHeight - 20) / 2, 22, 20 };
    }

    juce::Colour holderColour(const std::string& holder) const
    {
        const auto it = state.session.peers().find(juce::String(holder));
        if (it != state.session.peers().end() && it->second.color.isNotEmpty())
            return juce::Colour::fromString("ff" + it->second.color.substring(1));
        return juce::Colours::orange;
    }

    void timerCallback() override
    {
        if (state.engine.transport().playing.load()) repaint();
    }

    AppState& state;
    double samplesPerPixel = 1200.0; // ~40 px/sec at 48k
    std::string draggingClip, draggingTrack;
    int64_t dragOriginStart = 0;
};

} // namespace daw::app
