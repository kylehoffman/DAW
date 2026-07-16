// U1 arrangement editor (DAWdesign.md §3 conventions): overview strip,
// bars/beats ruler with loop brace, zoom-adaptive grid with snapping
// (Alt bypasses), waveform clips, trim handles, clip selection, scroll +
// pointer-centered zoom, presence cursors, lock badges.
#pragma once

#include "AppState.h"
#include "Timebase.h"
#include <juce_gui_basics/juce_gui_basics.h>
#include <array>

namespace daw::app
{

class ArrangementView : public juce::Component,
                        public juce::FileDragAndDropTarget,
                        private juce::Timer
{
public:
    static constexpr int kTrackHeight = 64;
    static constexpr int kHeaderWidth = 140;
    static constexpr int kOverviewHeight = 22;
    static constexpr int kRulerHeight = 26;
    static constexpr int kTopChrome = kOverviewHeight + kRulerHeight;
    static constexpr int kTrimGripPx = 6;

    std::function<void(const std::string&)> onTrackSelected; // header click
    // U5: double-click a MIDI clip -> open it in the piano roll
    std::function<void(const std::string& trackId, const std::string& clipId)> onOpenMidiClip;

    explicit ArrangementView(AppState& s) : state(s)
    {
        setWantsKeyboardFocus(false);
        startTimerHz(30); // playhead animation
    }

    /** View-local keys, called from MainComponent::keyPressed. */
    bool handleKey(const juce::KeyPress& key)
    {
        const auto cmd = juce::ModifierKeys::commandModifier;
        if (key == juce::KeyPress('4', cmd, 0)) // snap toggle
        {
            tb.snapEnabled = !tb.snapEnabled;
            state.onToast ? state.onToast(tb.snapEnabled ? "snap on" : "snap off") : void();
            repaint();
            return true;
        }
        if (key == juce::KeyPress('z', juce::ModifierKeys(), 0)) return zoomToSelection();
        if (key.getTextCharacter() == '+' || key.getTextCharacter() == '=') return zoomStep(0.5);
        if (key.getTextCharacter() == '-') return zoomStep(2.0);
        return false;
    }

    // ------------------------------------------------------------------ paint
    void paint(juce::Graphics& g) override
    {
        syncTimebase();
        g.fillAll(juce::Colour(0xff1d2126));
        paintOverview(g);
        paintRuler(g);

        // grid lines behind the lanes
        const int lanesTop = kTopChrome;
        const int64_t step = tb.gridStepSamples();
        g.saveState();
        g.reduceClipRegion(kHeaderWidth, lanesTop, getWidth() - kHeaderWidth,
                           getHeight() - lanesTop);
        for (int64_t s = firstGridLine(step); ; s += step)
        {
            const int x = xOf(s);
            if (x > getWidth()) break;
            g.setColour(juce::Colours::white.withAlpha(tb.isBarLine(s) ? 0.09f : 0.045f));
            g.fillRect(x, lanesTop, 1, getHeight() - lanesTop);
        }
        g.restoreState();

        int y = lanesTop;
        for (const auto& t : state.model.tracks)
        {
            paintTrackRow(g, t, y);
            y += kTrackHeight;
        }

        paintPresence(g);

        // playhead across ruler + lanes
        const int px = xOf(state.engine.transport().position.load());
        if (px >= kHeaderWidth)
        {
            g.setColour(juce::Colours::white);
            g.fillRect(px, kOverviewHeight, 1, getHeight() - kOverviewHeight);
        }
    }

    // ------------------------------------------------------------------ mouse
    void mouseDown(const juce::MouseEvent& e) override
    {
        gesture = Gesture::None;
        if (e.y < kOverviewHeight) { jumpOverview(e.x); gesture = Gesture::Overview; return; }
        if (e.y < kTopChrome) { rulerMouseDown(e); return; }

        const int row = (e.y - kTopChrome) / kTrackHeight;
        if (row < 0 || row >= (int) state.model.tracks.size())
        {
            state.clearClipSelection();
            return;
        }
        const auto& t = state.model.tracks[(size_t) row];
        const int rowY = kTopChrome + row * kTrackHeight;

        if (e.x < kHeaderWidth) { headerMouseDown(e, t, rowY); return; }

        for (const auto& c : t.clips)
        {
            const auto r = clipRect(c, rowY);
            if (!r.contains(e.getPosition())) continue;

            if (e.mods.isPopupMenu()) { clipMenu(t.id, c.id); return; }
            state.selectClip(t.id, c.id);
            if (e.getNumberOfClicks() == 2)
            {
                if (c.isMidi) // U5: MIDI clips open the piano roll
                {
                    if (onOpenMidiClip) onOpenMidiClip(t.id, c.id);
                }
                else
                    state.splitClipAt(t.id, c.id, sampleAt(e.x)); // audio: split
                return;
            }
            if (!state.beginClipGesture(t.id, c.id)) return; // peer lock: toast shown
            dragTrack = t.id;
            dragClip = c.id;
            dragOriginal = c;
            // edge grips = trim; body = move
            if (e.x - r.getX() <= kTrimGripPx) gesture = Gesture::TrimLeft;
            else if (r.getRight() - e.x <= kTrimGripPx) gesture = Gesture::TrimRight;
            else gesture = Gesture::Move;
            return;
        }

        if (e.mods.isPopupMenu()) // empty lane: paste
        {
            juce::PopupMenu menu;
            menu.addItem(1, "Paste clip", state.hasClipboard());
            if (t.kind == engine::TrackKind::Instrument) // U5
                menu.addItem(2, "New MIDI clip (4 bars)");
            menu.showMenuAsync(juce::PopupMenu::Options().withTargetComponent(this),
                               [this, tid = t.id, at = snapped(sampleAt(e.x), e)](int choice) {
                                   if (choice == 1) state.pasteClip(tid, at);
                                   if (choice == 2)
                                       state.addMidiClip(tid, at,
                                           (int64_t) (tb.samplesPerBar() * 4));
                               });
            return;
        }
        // empty lane: select track lane target, seek + share cursor
        state.clearClipSelection();
        const auto sample = snapped(sampleAt(e.x), e);
        state.engine.transport().seek(sample);
        state.sendCursor(t.id, sample);
        repaint();
    }

    void mouseDrag(const juce::MouseEvent& e) override
    {
        switch (gesture)
        {
            case Gesture::Overview: jumpOverview(e.x); return;
            case Gesture::Scrub:
                state.engine.transport().seek(snapped(sampleAt(e.x), e));
                repaint();
                return;
            case Gesture::LoopStart:
            case Gesture::LoopEnd:
            {
                const int64_t s = snapped(sampleAt(e.x), e);
                auto lo = state.model.loopStart, hi = state.model.loopEnd;
                (gesture == Gesture::LoopStart ? lo : hi) = s;
                pendingLoop = { std::min(lo, hi), std::max(lo, hi) };
                repaint();
                return;
            }
            case Gesture::Move:
            {
                const int64_t delta = (int64_t) (e.getDistanceFromDragStartX() * tb.samplesPerPixel);
                state.moveClip(dragTrack, dragClip,
                               snapped(dragOriginal.start + delta, e, edgeTargets(dragClip)));
                state.sendCursor(dragTrack, std::max<int64_t>(0, dragOriginal.start + delta));
                return;
            }
            case Gesture::TrimLeft:
            {
                const int64_t delta = (int64_t) (e.getDistanceFromDragStartX() * tb.samplesPerPixel);
                state.trimClipLeft(dragTrack, dragClip,
                                   snapped(dragOriginal.start + delta, e), dragOriginal);
                return;
            }
            case Gesture::TrimRight:
            {
                const int64_t end = dragOriginal.start + dragOriginal.length
                                    + (int64_t) (e.getDistanceFromDragStartX() * tb.samplesPerPixel);
                state.trimClipRight(dragTrack, dragClip, snapped(end, e), dragOriginal);
                return;
            }
            case Gesture::Fader: // horizontal drag across the fader bar
            {
                const auto fr = faderRect(mixRowY);
                const double norm = juce::jlimit(0.0, 1.0,
                    (e.x - fr.getX()) / (double) fr.getWidth());
                state.setTrackGainPan(mixTrack, juce::jmap(norm, 0.0, 1.0, -60.0, 6.0),
                                      mixOriginPan);
                return;
            }
            case Gesture::Pan:
            {
                const auto pr = panRect(mixRowY);
                const double norm = juce::jlimit(0.0, 1.0,
                    (e.x - pr.getX()) / (double) pr.getWidth());
                state.setTrackGainPan(mixTrack, mixOriginGain, norm * 2.0 - 1.0);
                return;
            }
            case Gesture::TrackReorder:
            {
                // live row hint while dragging vertically over headers
                reorderTargetRow = juce::jlimit(0, (int) state.model.tracks.size() - 1,
                                                (e.y - kTopChrome) / kTrackHeight);
                repaint();
                return;
            }
            default: return;
        }
    }

    void mouseUp(const juce::MouseEvent& e) override
    {
        if (gesture == Gesture::LoopStart || gesture == Gesture::LoopEnd)
        {
            if (pendingLoop.second > pendingLoop.first)
                state.setLoop(pendingLoop.first, pendingLoop.second, true);
        }
        if (gesture == Gesture::Move || gesture == Gesture::TrimLeft
            || gesture == Gesture::TrimRight)
            state.endClipGesture(); // lock release + undo-group seal
        if (gesture == Gesture::Fader || gesture == Gesture::Pan)
            state.endMixGesture(); // whole drag = one undo step
        if (gesture == Gesture::TrackReorder && reorderTargetRow >= 0
            && e.getDistanceFromDragStartY() != 0)
            state.reorderTrack(reorderTrackId, reorderTargetRow);
        reorderTargetRow = -1;
        gesture = Gesture::None;
        dragClip.clear();
        repaint();
    }

    void mouseWheelMove(const juce::MouseEvent& e, const juce::MouseWheelDetails& w) override
    {
        if (e.mods.isCommandDown()) // pointer-centered zoom
        {
            const double factor = w.deltaY > 0 ? 0.85 : 1.18;
            scrollOrigin = tb.zoomAbout(factor, sampleAt(e.x),
                                        (double) (e.x - kHeaderWidth));
        }
        else // horizontal scroll (natural on trackpads via deltaX, wheel via deltaY)
        {
            const double d = (std::abs(w.deltaX) > std::abs(w.deltaY) ? w.deltaX : w.deltaY);
            scrollOrigin = std::max<int64_t>(0,
                scrollOrigin - (int64_t) (d * 600.0 * tb.samplesPerPixel));
        }
        repaint();
    }

    void mouseMagnify(const juce::MouseEvent& e, float scale) override
    {
        scrollOrigin = tb.zoomAbout(1.0 / scale, sampleAt(e.x),
                                    (double) (e.x - kHeaderWidth));
        repaint();
    }

    /** Cmd+L: loop the selected clip (or toggle loop off when none). */
    void loopSelection()
    {
        if (const auto* c = state.selectedClipModel())
            state.setLoop(c->start, c->start + c->length, true);
        else
            state.toggleLoop();
    }

    // ---- file drop = add clip ------------------------------------------------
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
        const int row = (y - kTopChrome) / kTrackHeight;
        if (y < kTopChrome || row < 0 || row >= (int) state.model.tracks.size()) return;
        state.addClipFromFile(state.model.tracks[(size_t) row].id,
                              juce::File(files[0]), tb.snap(sampleAt(x), !tb.snapEnabled));
    }

private:
    enum class Gesture { None, Overview, Scrub, LoopStart, LoopEnd, Move, TrimLeft, TrimRight,
                         Fader, Pan, TrackReorder };

    // ------------------------------------------------------------- coordinates
    void syncTimebase()
    {
        tb.sampleRate = state.model.sampleRate;
        tb.tempoBpm = state.tempoBpm();
    }

    int xOf(int64_t sample) const
    {
        return kHeaderWidth + (int) tb.sampleToX(sample - scrollOrigin);
    }
    int64_t sampleAt(int x) const
    {
        return std::max<int64_t>(0, scrollOrigin + tb.xToSample((double) (x - kHeaderWidth)));
    }
    int64_t snapped(int64_t sample, const juce::MouseEvent& e,
                    const std::vector<int64_t>& targets = {}) const
    {
        return tb.snap(sample, e.mods.isAltDown() || !tb.snapEnabled, targets);
    }
    int64_t firstGridLine(int64_t step) const { return ((scrollOrigin + step - 1) / step) * step; }

    /** Other clips' edges on all tracks (snap magnetism targets). */
    std::vector<int64_t> edgeTargets(const std::string& excludeClip) const
    {
        std::vector<int64_t> targets;
        for (const auto& t : state.model.tracks)
            for (const auto& c : t.clips)
                if (c.id != excludeClip)
                {
                    targets.push_back(c.start);
                    targets.push_back(c.start + c.length);
                }
        return targets;
    }

    int64_t projectEnd() const
    {
        int64_t end = (int64_t) (tb.sampleRate * 30); // 30 s minimum canvas
        for (const auto& t : state.model.tracks)
            for (const auto& c : t.clips) end = std::max(end, c.start + c.length);
        return end;
    }

    // ------------------------------------------------------------------ chrome
    void paintOverview(juce::Graphics& g)
    {
        const auto area = juce::Rectangle<int>(kHeaderWidth, 0,
                                               getWidth() - kHeaderWidth, kOverviewHeight);
        g.setColour(juce::Colour(0xff14171a));
        g.fillRect(0, 0, getWidth(), kOverviewHeight);
        const double sppOv = (double) projectEnd() / std::max(1, area.getWidth());
        int row = 0;
        for (const auto& t : state.model.tracks)
        {
            const int yy = 3 + (row * (kOverviewHeight - 6))
                               / std::max(1, (int) state.model.tracks.size());
            const int hh = std::max(1, (kOverviewHeight - 6)
                                           / std::max(1, (int) state.model.tracks.size()));
            g.setColour(juce::Colour(0xff3f6ea5).withAlpha(0.8f));
            for (const auto& c : t.clips)
                g.fillRect(area.getX() + (int) (c.start / sppOv), yy,
                           std::max(1, (int) (c.length / sppOv)), hh);
            ++row;
        }
        // visible window
        const int wx = area.getX() + (int) (scrollOrigin / sppOv);
        const int ww = std::max(6, (int) ((area.getWidth() * tb.samplesPerPixel) / sppOv));
        g.setColour(juce::Colours::white.withAlpha(0.18f));
        g.fillRoundedRectangle((float) wx, 1.0f, (float) ww, (float) kOverviewHeight - 2, 3.0f);
    }

    void jumpOverview(int mouseX)
    {
        const double sppOv = (double) projectEnd() / std::max(1, getWidth() - kHeaderWidth);
        const int64_t centre = (int64_t) ((mouseX - kHeaderWidth) * sppOv);
        const int64_t visible = (int64_t) ((getWidth() - kHeaderWidth) * tb.samplesPerPixel);
        scrollOrigin = std::max<int64_t>(0, centre - visible / 2);
        repaint();
    }

    void paintRuler(juce::Graphics& g)
    {
        const auto area = juce::Rectangle<int>(0, kOverviewHeight, getWidth(), kRulerHeight);
        g.setColour(juce::Colour(0xff22262c));
        g.fillRect(area);

        const int64_t step = tb.gridStepSamples();
        g.setFont(juce::FontOptions(10.0f));
        for (int64_t s = firstGridLine(step); ; s += step)
        {
            const int x = xOf(s);
            if (x > getWidth()) break;
            const bool bar = tb.isBarLine(s);
            g.setColour(juce::Colours::white.withAlpha(bar ? 0.5f : 0.22f));
            g.fillRect(x, area.getBottom() - (bar ? 10 : 5), 1, bar ? 10 : 5);
            if (bar)
            {
                g.setColour(juce::Colours::white.withAlpha(0.65f));
                g.drawText(showMinSec ? tb.minSecText(s) : tb.barsBeatsText(s),
                           x + 3, area.getY() + 2, 60, 12, juce::Justification::left);
            }
        }

        // loop brace
        const auto [lo, hi] = activeLoopRange();
        if (hi > lo)
        {
            const int x1 = xOf(lo), x2 = xOf(hi);
            g.setColour(state.model.loopEnabled ? juce::Colour(0xffd08a2b)
                                                : juce::Colours::white.withAlpha(0.25f));
            g.fillRect(x1, area.getY() + 1, std::max(2, x2 - x1), 4);
            g.fillRect(x1, area.getY() + 1, 2, kRulerHeight - 2);   // grips
            g.fillRect(x2 - 2, area.getY() + 1, 2, kRulerHeight - 2);
        }
    }

    std::pair<int64_t, int64_t> activeLoopRange() const
    {
        if (gesture == Gesture::LoopStart || gesture == Gesture::LoopEnd)
            return pendingLoop;
        return { state.model.loopStart, state.model.loopEnd };
    }

    void rulerMouseDown(const juce::MouseEvent& e)
    {
        const auto [lo, hi] = activeLoopRange();
        if (hi > lo)
        {
            if (std::abs(e.x - xOf(lo)) <= 5) { gesture = Gesture::LoopStart; pendingLoop = { lo, hi }; return; }
            if (std::abs(e.x - xOf(hi)) <= 5) { gesture = Gesture::LoopEnd; pendingLoop = { lo, hi }; return; }
        }
        gesture = Gesture::Scrub;
        state.engine.transport().seek(snapped(sampleAt(e.x), e));
        repaint();
    }

    // ------------------------------------------------------------------- rows
    // ---- header geometry (U2: name row, button row, fader/pan row) -----------
    juce::Rectangle<int> colorSwatchRect(int y) const { return { 6, y + 6, 12, 12 }; }
    juce::Rectangle<int> nameRect(int y) const { return { 24, y + 3, kHeaderWidth - 54, 17 }; }
    juce::Rectangle<int> buttonRect(int y, int index) const // M S R I
    {
        return { 6 + index * 24, y + 23, 20, 16 };
    }
    juce::Rectangle<int> faderRect(int y) const { return { 6, y + 45, kHeaderWidth - 62, 12 }; }
    juce::Rectangle<int> panRect(int y) const { return { kHeaderWidth - 50, y + 45, 44, 12 }; }

    juce::Colour trackColour(const engine::TrackModel& t) const
    {
        if (t.colorHex.size() == 7 && t.colorHex[0] == '#')
            return juce::Colour::fromString("ff" + juce::String(t.colorHex).substring(1));
        return juce::Colour(0xff3f6ea5); // default until the user picks one
    }

    void paintTrackRow(juce::Graphics& g, const engine::TrackModel& t, int y)
    {
        // solo anywhere grays every non-solo lane (universal convention)
        bool anySolo = false;
        for (const auto& other : state.model.tracks) anySolo = anySolo || other.solo;
        const bool silenced = t.mute || (anySolo && !t.solo);

        g.setColour(juce::Colour(0xff272c33).withAlpha(silenced ? 0.55f : 1.0f));
        g.fillRect(juce::Rectangle<int>(0, y, getWidth(), kTrackHeight).withTrimmedBottom(1));

        const bool selected = state.selectedTrack() == t.id;
        g.setColour(selected ? juce::Colour(0xff3d4a5c) : juce::Colour(0xff323942));
        g.fillRect(0, y, kHeaderWidth, kTrackHeight - 1);
        g.setColour(trackColour(t));
        g.fillRect(0, y, 3, kTrackHeight - 1); // color edge doubles as accent

        // row 1: swatch + name (+ avatars of peers working here)
        g.setColour(trackColour(t));
        g.fillRoundedRectangle(colorSwatchRect(y).toFloat(), 2.0f);
        g.setColour(juce::Colours::white.withAlpha(selected ? 1.0f : 0.8f));
        g.setFont(juce::FontOptions(12.0f, selected ? juce::Font::bold : 0));
        g.drawText(t.name.empty() ? t.id : t.name, nameRect(y),
                   juce::Justification::centredLeft);
        paintHeaderAvatars(g, t.id, y);

        // row 2: M S R I chips
        struct Chip { const char* label; bool on; juce::Colour onColour; };
        const Chip chips[4] = {
            { "M", t.mute, juce::Colour(0xffd0a02b) },
            { "S", t.solo, juce::Colour(0xff2b9ed0) },
            { "R", state.isArmed(t.id), juce::Colour(0xffd04a2b) },
            { "I", state.monitoredTrack() == t.id, juce::Colour(0xffd08a2b) },
        };
        const int chipCount = t.kind == engine::TrackKind::Audio ? 4 : 2; // bus/return: M S only
        for (int i = 0; i < chipCount; ++i)
        {
            const auto r = buttonRect(y, i);
            g.setColour(chips[i].on ? chips[i].onColour : juce::Colour(0xff454d57));
            g.fillRoundedRectangle(r.toFloat(), 3.0f);
            g.setColour(chips[i].on ? juce::Colours::black : juce::Colours::white.withAlpha(0.7f));
            g.setFont(juce::FontOptions(10.0f, juce::Font::bold));
            g.drawText(chips[i].label, r, juce::Justification::centred);
        }

        // row 3: gain fader + pan
        const auto fr = faderRect(y);
        g.setColour(juce::Colour(0xff1a1e23));
        g.fillRoundedRectangle(fr.toFloat(), 3.0f);
        const float norm = juce::jmap(juce::jlimit(-60.0f, 6.0f, t.gainDb), -60.0f, 6.0f, 0.0f, 1.0f);
        g.setColour(trackColour(t).withAlpha(0.85f));
        g.fillRoundedRectangle(fr.toFloat().withWidth(std::max(3.0f, norm * fr.getWidth())), 3.0f);
        g.setColour(juce::Colours::white.withAlpha(0.5f));
        g.setFont(juce::FontOptions(8.5f));
        g.drawText(juce::String(t.gainDb, 1) + "dB", fr, juce::Justification::centred);

        const auto pr = panRect(y);
        g.setColour(juce::Colour(0xff1a1e23));
        g.fillRoundedRectangle(pr.toFloat(), 3.0f);
        const float px = pr.getX() + (t.pan * 0.5f + 0.5f) * pr.getWidth();
        g.setColour(juce::Colours::white.withAlpha(0.15f));
        g.fillRect(pr.getCentreX(), pr.getY() + 2, 1, pr.getHeight() - 4); // centre detent
        g.setColour(juce::Colours::white.withAlpha(0.8f));
        g.fillRoundedRectangle(px - 2.0f, (float) pr.getY() + 1, 4.0f, (float) pr.getHeight() - 2, 2.0f);

        g.saveState();
        g.reduceClipRegion(kHeaderWidth, y, getWidth() - kHeaderWidth, kTrackHeight);
        for (const auto& c : t.clips) paintClip(g, t, c, y);
        if (silenced)
        {
            g.setColour(juce::Colour(0xff1d2126).withAlpha(0.45f));
            g.fillRect(kHeaderWidth, y, getWidth() - kHeaderWidth, kTrackHeight - 1);
        }
        g.restoreState();
    }

    /** §10: colored avatar chips for peers whose cursor/lock is on this
        track — "X is working here". */
    void paintHeaderAvatars(juce::Graphics& g, const std::string& trackId, int y)
    {
        int x = kHeaderWidth - 18;
        for (const auto& [userId, peer] : state.session.peers())
        {
            const auto cursor = peer.lastMessage.getProperty("cursor", juce::var());
            bool here = cursor.isObject()
                        && cursor.getProperty("trackId", "").toString().toStdString() == trackId;
            if (!here) // also: holding a lock on any clip of this track
                for (const auto& [obj, holder] : state.session.locks())
                    if (holder == userId.toStdString() && clipIsOnTrack(obj, trackId)) here = true;
            if (!here) continue;
            g.setColour(holderColour(userId.toStdString()));
            g.fillEllipse((float) x, (float) y + 4, 12.0f, 12.0f);
            g.setColour(juce::Colours::black);
            g.setFont(juce::FontOptions(8.0f, juce::Font::bold));
            g.drawText(userId.substring(0, 1).toUpperCase(),
                       x, y + 4, 12, 12, juce::Justification::centred);
            x -= 14;
        }
    }

    bool clipIsOnTrack(const std::string& clipId, const std::string& trackId) const
    {
        for (const auto& t : state.model.tracks)
            if (t.id == trackId)
                for (const auto& c : t.clips)
                    if (c.id == clipId) return true;
        return false;
    }

    void paintClip(juce::Graphics& g, const engine::TrackModel& t,
                   const engine::ClipModel& c, int rowY)
    {
        const auto r = clipRect(c, rowY);
        if (r.getRight() < kHeaderWidth || r.getX() > getWidth()) return;
        const bool placeholder = !c.isMidi && state.cache.get(c.assetRef) == nullptr;
        const bool isSelected = state.selectedClip().clipId == c.id;
        // clips inherit the track color (U2: color propagates everywhere)
        const auto base = placeholder ? juce::Colour(0xff5a5245) : trackColour(t);

        g.setColour(base.withAlpha(dragClip == c.id ? 0.95f : 0.75f));
        g.fillRoundedRectangle(r.toFloat(), 4.0f);

        // U5: MIDI clips show a mini note preview instead of a waveform
        if (c.isMidi && !c.notes.empty())
        {
            int lo = 127, hi = 0;
            for (const auto& n : c.notes)
            {
                lo = std::min(lo, n.pitch);
                hi = std::max(hi, n.pitch);
            }
            const float span = (float) std::max(1, hi - lo + 1);
            g.setColour(juce::Colours::white.withAlpha(0.75f));
            for (const auto& n : c.notes)
            {
                const float nx = r.getX() + (float) n.start / (float) tb.samplesPerPixel;
                const float nw = std::max(2.0f, (float) n.length / (float) tb.samplesPerPixel);
                const float rowH = (r.getHeight() - 16) / span;
                const float ny = r.getY() + 12 + (hi - n.pitch) * rowH;
                g.fillRect(nx, ny, nw, std::max(1.5f, rowH - 1));
            }
        }

        // waveform from the peak cache
        if (const auto peaks = state.cache.peaksFor(c.assetRef))
        {
            g.setColour(juce::Colours::white.withAlpha(0.55f));
            const float midY = (float) r.getCentreY();
            const float half = (float) (r.getHeight() - 14) * 0.5f;
            const int x0 = std::max(r.getX(), kHeaderWidth);
            for (int x = x0; x < std::min(r.getRight(), getWidth()); ++x)
            {
                const int64_t s0 = c.offset + (int64_t) ((x - r.getX()) * tb.samplesPerPixel);
                const int64_t s1 = s0 + (int64_t) tb.samplesPerPixel;
                const size_t b0 = (size_t) (s0 / engine::WaveformPeaks::kSamplesPerBucket);
                const size_t b1 = std::min(peaks->buckets.size(),
                                           (size_t) (s1 / engine::WaveformPeaks::kSamplesPerBucket) + 1);
                if (b0 >= peaks->buckets.size()) break;
                float lo = 1.0f, hi = -1.0f;
                for (size_t b = b0; b < b1; ++b)
                {
                    lo = std::min(lo, peaks->buckets[b].first);
                    hi = std::max(hi, peaks->buckets[b].second);
                }
                g.fillRect((float) x, midY - hi * half, 1.0f,
                           std::max(1.0f, (hi - lo) * half));
            }
        }

        if (state.session.isLockedByPeer(c.id))
        {
            g.setColour(holderColour(state.session.locks().at(c.id)));
            g.drawRoundedRectangle(r.toFloat().reduced(1.0f), 4.0f, 2.0f);
        }
        else if (isSelected)
        {
            g.setColour(juce::Colours::white.withAlpha(0.9f));
            g.drawRoundedRectangle(r.toFloat().reduced(1.0f), 4.0f, 1.5f);
        }

        g.setColour(juce::Colours::white.withAlpha(0.8f));
        g.setFont(11.0f);
        g.drawText(placeholder ? c.id + " (syncing…)" : c.id,
                   r.reduced(6, 2), juce::Justification::topLeft);
    }

    void paintPresence(juce::Graphics& g)
    {
        for (const auto& [userId, peer] : state.session.peers())
        {
            const auto cursor = peer.lastMessage.getProperty("cursor", juce::var());
            if (!cursor.isObject()) continue;
            const int row = trackRowIndex(cursor.getProperty("trackId", "").toString().toStdString());
            if (row < 0) continue;
            const int x = xOf((int64_t) (double) cursor.getProperty("tick", 0.0));
            if (x < kHeaderWidth) continue;
            g.setColour(holderColour(userId.toStdString()));
            g.fillRect(x, kTopChrome + row * kTrackHeight, 2, kTrackHeight);
            g.setFont(10.0f);
            g.drawText(userId, x + 4, kTopChrome + row * kTrackHeight + 2, 100, 12,
                       juce::Justification::left);
        }
    }

    void headerMouseDown(const juce::MouseEvent& e, const engine::TrackModel& t, int rowY)
    {
        if (e.mods.isPopupMenu())
        {
            juce::PopupMenu menu;
            menu.addItem("Rename track", [this, tid = t.id, rowY] { beginRename(tid, rowY); });
            menu.addItem("Delete track", [this, trackId = t.id] { state.removeTrack(trackId); });
            menu.showMenuAsync(juce::PopupMenu::Options().withTargetComponent(this));
            return;
        }
        if (colorSwatchRect(rowY).contains(e.getPosition())) { colorMenu(t.id); return; }
        if (e.getNumberOfClicks() == 2 && nameRect(rowY).contains(e.getPosition()))
        {
            beginRename(t.id, rowY);
            return;
        }
        const std::array<std::function<void()>, 4> chipActions = {
            [&] { state.setTrackMute(t.id, !t.mute); },
            [&] { state.setTrackSolo(t.id, !t.solo); },
            [&] { state.toggleArm(t.id); },
            [&] { state.toggleMonitor(t.id); },
        };
        const int chipCount = t.kind == engine::TrackKind::Audio ? 4 : 2;
        for (int i = 0; i < chipCount; ++i)
            if (buttonRect(rowY, i).contains(e.getPosition()))
            {
                chipActions[(size_t) i]();
                repaint();
                return;
            }
        if (faderRect(rowY).contains(e.getPosition()) || panRect(rowY).contains(e.getPosition()))
        {
            gesture = faderRect(rowY).contains(e.getPosition()) ? Gesture::Fader : Gesture::Pan;
            mixTrack = t.id;
            mixRowY = rowY;
            mixOriginGain = t.gainDb;
            mixOriginPan = t.pan;
            state.beginMixGesture();
            if (e.getNumberOfClicks() == 2) // double-click resets (0 dB / centre)
                state.setTrackGainPan(t.id, gesture == Gesture::Fader ? 0.0 : t.gainDb,
                                      gesture == Gesture::Pan ? 0.0 : t.pan);
            return;
        }
        state.selectTrack(t.id);
        if (onTrackSelected) onTrackSelected(t.id);
        gesture = Gesture::TrackReorder; // drag vertically to reorder
        reorderTrackId = t.id;
    }

    void beginRename(const std::string& trackId, int rowY)
    {
        renameEditor = std::make_unique<juce::TextEditor>();
        addAndMakeVisible(*renameEditor);
        renameEditor->setBounds(nameRect(rowY).expanded(2));
        for (const auto& t : state.model.tracks)
            if (t.id == trackId) renameEditor->setText(t.name.empty() ? t.id : t.name);
        renameEditor->selectAll();
        renameEditor->grabKeyboardFocus();
        renameEditor->onReturnKey = [this, trackId] {
            state.renameTrack(trackId, renameEditor->getText());
            renameEditor = nullptr; // deletes the editor (safe: last statement)
        };
        renameEditor->onEscapeKey = [this] { renameEditor = nullptr; };
        renameEditor->onFocusLost = [this] { renameEditor = nullptr; };
    }

    void colorMenu(const std::string& trackId)
    {
        static const char* palette[] = { "#e6194b", "#f58231", "#d0a02b", "#3cb44b",
                                         "#46b8b0", "#4363d8", "#911eb4", "#f032e6",
                                         "#9a6324", "#808080" };
        juce::PopupMenu menu;
        for (const auto* hex : palette)
        {
            juce::PopupMenu::Item item { juce::String(hex) };
            item.itemID = -1;
            item.action = [this, trackId, hex] { state.setTrackColor(trackId, hex); };
            item.colour = juce::Colour::fromString("ff" + juce::String(hex).substring(1));
            menu.addItem(std::move(item));
        }
        menu.showMenuAsync(juce::PopupMenu::Options().withTargetComponent(this));
    }

    void clipMenu(const std::string& tid, const std::string& cid)
    {
        juce::PopupMenu menu;
        menu.addItem("Delete clip", [this, tid, cid] { state.removeClip(tid, cid); });
        menu.addItem("Copy clip", [this, tid, cid] { state.copyClip(tid, cid); });
        menu.addItem("Cut clip", [this, tid, cid] { state.cutClip(tid, cid); });
        menu.addItem("Duplicate clip", [this, tid, cid] { state.duplicateClip(tid, cid); });
        menu.showMenuAsync(juce::PopupMenu::Options().withTargetComponent(this));
    }

    bool zoomToSelection()
    {
        const auto* c = state.selectedClipModel();
        if (c == nullptr) return false;
        const int width = std::max(60, getWidth() - kHeaderWidth);
        tb.samplesPerPixel = juce::jlimit(Timebase::kMinSpp, Timebase::kMaxSpp,
                                          (double) c->length * 1.2 / width);
        scrollOrigin = std::max<int64_t>(0, c->start - (int64_t) (0.1 * c->length));
        repaint();
        return true;
    }

    bool zoomStep(double factor)
    {
        const int64_t centre = sampleAt(kHeaderWidth + (getWidth() - kHeaderWidth) / 2);
        scrollOrigin = tb.zoomAbout(factor, centre,
                                    (double) (getWidth() - kHeaderWidth) / 2.0);
        repaint();
        return true;
    }

    juce::Rectangle<int> clipRect(const engine::ClipModel& c, int rowY) const
    {
        const int x = xOf(c.start);
        return { x, rowY + 6,
                 std::max(24, (int) (c.length / tb.samplesPerPixel)), kTrackHeight - 13 };
    }

    int trackRowIndex(const std::string& trackId) const
    {
        for (size_t i = 0; i < state.model.tracks.size(); ++i)
            if (state.model.tracks[i].id == trackId) return (int) i;
        return -1;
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
    Timebase tb;
    int64_t scrollOrigin = 0; // timeline sample at x = kHeaderWidth
    bool showMinSec = false;  // ruler display toggle (bars/beats default)

    Gesture gesture = Gesture::None;
    std::string dragClip, dragTrack;
    engine::ClipModel dragOriginal;
    std::pair<int64_t, int64_t> pendingLoop { 0, 0 };

    // header gestures (U2)
    std::string mixTrack, reorderTrackId;
    int mixRowY = 0;
    double mixOriginGain = 0.0, mixOriginPan = 0.0;
    int reorderTargetRow = -1;
    std::unique_ptr<juce::TextEditor> renameEditor;
};

} // namespace daw::app
