// U5 piano roll (DAWdesign §7): pitch vertical (keyboard down the left
// edge), time horizontal on the shared musical grid. Notes are draggable
// bars: double-click empty = draw (one grid step), drag = move pitch+time
// (snap; Alt bypasses), right-edge drag = resize, right-click = delete,
// click = select (Shift extends), Delete key removes the selection.
// Velocity lane below (drag bars; brighter = harder). Quantize with
// strength, scale highlighting (root + scale graying off-scale rows), and
// Fold (hide pitches with no notes). CC lanes / MPE / grooves are v1.x.
//
// Edits are the same CRDT note ops peers see live; note drags take the
// clip-level lock through AppState (one editor per clip at a time).
#pragma once

#include "AppState.h"
#include "Timebase.h"
#include <juce_gui_basics/juce_gui_basics.h>

namespace daw::app
{

class PianoRollPanel : public juce::Component,
                       private juce::Timer
{
public:
    static constexpr int kPanelH = 340;
    static constexpr int kKeysW = 56;
    static constexpr int kToolbarH = 26;
    static constexpr int kVelLaneH = 52;
    static constexpr int kRowH = 9;

    explicit PianoRollPanel(AppState& s) : state(s)
    {
        tb.samplesPerPixel = 300.0;
        quantizeBtn.onClick = [this] { quantizeSelection(); };
        foldBtn.setClickingTogglesState(true);
        foldBtn.onClick = [this] { repaint(); };
        rootBox.addItemList({ "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" }, 1);
        rootBox.setSelectedId(1, juce::dontSendNotification);
        scaleBox.addItemList({ "Off", "Major", "Minor", "Pent. Maj", "Pent. Min" }, 1);
        scaleBox.setSelectedId(1, juce::dontSendNotification);
        rootBox.onChange = [this] { repaint(); };
        scaleBox.onChange = [this] { repaint(); };
        strengthSlider.setRange(0.0, 100.0, 1.0);
        strengthSlider.setValue(100.0);
        strengthSlider.setSliderStyle(juce::Slider::LinearBar);
        strengthSlider.setTextValueSuffix("%");
        for (auto* c : std::initializer_list<juce::Component*>{
                 &quantizeBtn, &strengthSlider, &foldBtn, &rootBox, &scaleBox })
        {
            if (auto* b = dynamic_cast<juce::Button*>(c)) b->setWantsKeyboardFocus(false);
            addAndMakeVisible(c);
        }
        setWantsKeyboardFocus(true);
        startTimerHz(30);
    }

    /** Target one MIDI clip (from an arrangement double-click). */
    void setClip(const std::string& trackId, const std::string& clipId)
    {
        trackId_ = trackId;
        clipId_ = clipId;
        selection.clear();
        scrollPitch = 84; // top row ~C6
        repaint();
    }
    const std::string& clipId() const { return clipId_; }

    void resized() override
    {
        auto bar = getLocalBounds().removeFromTop(kToolbarH).reduced(2);
        quantizeBtn.setBounds(bar.removeFromLeft(70));
        bar.removeFromLeft(4);
        strengthSlider.setBounds(bar.removeFromLeft(90));
        bar.removeFromLeft(10);
        foldBtn.setBounds(bar.removeFromLeft(50));
        bar.removeFromLeft(10);
        rootBox.setBounds(bar.removeFromLeft(60));
        bar.removeFromLeft(4);
        scaleBox.setBounds(bar.removeFromLeft(90));
    }

    // ---- painting -------------------------------------------------------------

    void paint(juce::Graphics& g) override
    {
        g.fillAll(juce::Colour(0xff14171a));
        const auto* clip = findClip();
        if (clip == nullptr)
        {
            g.setColour(juce::Colours::white.withAlpha(0.4f));
            g.drawText("double-click a MIDI clip in the arrangement to edit it",
                       getLocalBounds(), juce::Justification::centred);
            return;
        }
        syncTempo();

        const auto rows = visibleRows(*clip);
        const auto noteArea = noteAreaBounds();

        // rows + scale highlight
        for (int r = 0; r < (int) rows.size(); ++r)
        {
            const int pitch = rows[(size_t) r];
            const auto rowRect = rowBounds(r);
            if (rowRect.getBottom() < noteArea.getY() || rowRect.getY() > noteArea.getBottom())
                continue;
            const bool black = isBlackKey(pitch);
            const bool inScale = pitchInScale(pitch);
            g.setColour(black ? juce::Colour(0xff191d22) : juce::Colour(0xff1e2329));
            if (scaleBox.getSelectedId() > 1 && !inScale)
                g.setColour(juce::Colour(0xff14171a)); // gray out off-scale
            g.fillRect(rowRect);
            if (scaleBox.getSelectedId() > 1 && pitch % 12 == rootBox.getSelectedId() - 1)
            {
                g.setColour(juce::Colour(0xff2b4a6b).withAlpha(0.35f)); // root rows pop
                g.fillRect(rowRect);
            }

            // keyboard column
            g.setColour(black ? juce::Colours::black : juce::Colours::white.withAlpha(0.85f));
            g.fillRect(0, rowRect.getY(), kKeysW - 1, kRowH - 1);
            if (pitch % 12 == 0) // label octaves at C
            {
                g.setColour(black ? juce::Colours::white : juce::Colours::black);
                g.setFont(juce::FontOptions(7.5f));
                g.drawText("C" + juce::String(pitch / 12 - 2), 2, rowRect.getY(),
                           kKeysW - 6, kRowH, juce::Justification::centredRight);
            }
        }

        // grid lines (shared musical grid)
        const int64_t step = tb.gridStepSamples();
        g.setColour(juce::Colours::white.withAlpha(0.06f));
        for (int64_t sSample = 0; ; sSample += step)
        {
            const int x = kKeysW + (int) ((double) sSample / tb.samplesPerPixel);
            if (x > getWidth()) break;
            g.setColour(juce::Colours::white.withAlpha(tb.isBarLine(sSample) ? 0.14f : 0.06f));
            g.fillRect(x, noteArea.getY(), 1, noteArea.getHeight() + kVelLaneH);
        }

        // notes + velocity lane
        for (const auto& n : clip->notes)
        {
            const auto r = noteRect(*clip, n, rows);
            if (r.isEmpty()) continue;
            const bool sel = selection.count(n.id) > 0;
            const float bright = 0.45f + 0.55f * (float) n.velocity / 127.0f;
            g.setColour(juce::Colour(0xff5a8fd6).withMultipliedBrightness(bright)
                            .withAlpha(sel ? 1.0f : 0.85f));
            g.fillRoundedRectangle(r.toFloat(), 2.0f);
            if (sel)
            {
                g.setColour(juce::Colours::white);
                g.drawRoundedRectangle(r.toFloat(), 2.0f, 1.2f);
            }
            // velocity bar
            const auto vr = velRect(*clip, n);
            g.setColour(juce::Colour(0xff5a8fd6).withMultipliedBrightness(bright));
            g.fillRect(vr);
        }
        g.setColour(juce::Colours::white.withAlpha(0.25f));
        g.fillRect(0, noteArea.getBottom(), getWidth(), 1);
    }

    // ---- interaction ------------------------------------------------------------

    void mouseDown(const juce::MouseEvent& e) override
    {
        const auto* clip = findClip();
        if (clip == nullptr) return;
        const auto rows = visibleRows(*clip);

        // velocity lane drag
        if (e.y >= noteAreaBounds().getBottom())
        {
            dragMode = Drag::Velocity;
            state.beginMixGesture();
            mouseDrag(e);
            return;
        }
        // find a note under the mouse
        for (const auto& n : clip->notes)
        {
            const auto r = noteRect(*clip, n, rows);
            if (!r.contains(e.getPosition())) continue;
            if (e.mods.isPopupMenu())
            {
                state.removeNote(trackId_, clipId_, n.id); // right-click erases
                selection.erase(n.id);
                return;
            }
            if (!e.mods.isShiftDown() && selection.count(n.id) == 0) selection.clear();
            selection.insert(n.id);
            dragNote = n.id;
            dragOriginal = n;
            dragMode = e.x > r.getRight() - 5 ? Drag::Resize : Drag::Move;
            if (!state.beginClipGesture(trackId_, clipId_)) // clip lock
            {
                dragMode = Drag::None;
                dragNote.clear();
            }
            repaint();
            return;
        }
        if (e.getNumberOfClicks() == 2) // draw a note: one grid step long
        {
            const int rowIdx = (e.y - noteAreaBounds().getY()) / kRowH;
            if (rowIdx < 0 || rowIdx >= (int) rows.size()) return;
            const int64_t at = tb.snap(xToClipSample(e.x), e.mods.isAltDown());
            state.addNote(trackId_, clipId_, rows[(size_t) rowIdx], at,
                          tb.gridStepSamples(), 100);
            return;
        }
        selection.clear();
        repaint();
    }

    void mouseDrag(const juce::MouseEvent& e) override
    {
        const auto* clip = findClip();
        if (clip == nullptr) return;
        switch (dragMode)
        {
            case Drag::Move:
            {
                const auto rows = visibleRows(*clip);
                const int rowIdx = juce::jlimit(0, (int) rows.size() - 1,
                                                (e.y - noteAreaBounds().getY()) / kRowH);
                const int64_t rawStart = dragOriginal.start
                    + (int64_t) (e.getDistanceFromDragStartX() * tb.samplesPerPixel);
                state.setNoteField(trackId_, clipId_, dragNote, "start",
                                   (double) tb.snap(rawStart, e.mods.isAltDown()));
                state.setNoteField(trackId_, clipId_, dragNote, "pitch",
                                   (double) rows[(size_t) rowIdx]);
                return;
            }
            case Drag::Resize:
            {
                const int64_t rawEnd = dragOriginal.start + dragOriginal.length
                    + (int64_t) (e.getDistanceFromDragStartX() * tb.samplesPerPixel);
                const int64_t end = tb.snap(rawEnd, e.mods.isAltDown());
                state.setNoteField(trackId_, clipId_, dragNote, "length",
                                   (double) std::max<int64_t>(240, end - dragOriginal.start));
                return;
            }
            case Drag::Velocity:
            {
                // set velocity of the note whose column contains the mouse
                for (const auto& n : clip->notes)
                {
                    const auto vr = velRect(*clip, n);
                    if (e.x >= vr.getX() && e.x <= vr.getRight() + 2)
                    {
                        const auto lane = velLaneBounds();
                        const int vel = juce::jlimit(1, 127,
                            (int) (127.0 * (lane.getBottom() - e.y) / lane.getHeight()));
                        state.setNoteField(trackId_, clipId_, n.id, "vel", (double) vel);
                    }
                }
                return;
            }
            default: return;
        }
    }

    void mouseUp(const juce::MouseEvent&) override
    {
        if (dragMode == Drag::Move || dragMode == Drag::Resize)
            state.endClipGesture();
        if (dragMode == Drag::Velocity)
            state.endMixGesture();
        dragMode = Drag::None;
        dragNote.clear();
    }

    void mouseWheelMove(const juce::MouseEvent& e, const juce::MouseWheelDetails& w) override
    {
        if (e.mods.isCommandDown()) // horizontal zoom
        {
            tb.zoomAbout(w.deltaY > 0 ? 0.85 : 1.18, xToClipSample(e.x),
                         (double) (e.x - kKeysW));
            tb.samplesPerPixel = juce::jlimit(20.0, 4000.0, tb.samplesPerPixel);
        }
        else // vertical scroll through pitches
            scrollPitch = juce::jlimit(20, 120, scrollPitch + (w.deltaY > 0 ? 2 : -2));
        repaint();
    }

    bool keyPressed(const juce::KeyPress& key) override
    {
        if (key == juce::KeyPress::deleteKey || key == juce::KeyPress::backspaceKey)
        {
            for (const auto& id : std::set<std::string>(selection))
                state.removeNote(trackId_, clipId_, id);
            selection.clear();
            return true;
        }
        if (key == juce::KeyPress('u', juce::ModifierKeys::commandModifier, 0))
        {
            quantizeSelection();
            return true;
        }
        return false;
    }

private:
    enum class Drag { None, Move, Resize, Velocity };

    // ---- geometry ---------------------------------------------------------------

    juce::Rectangle<int> noteAreaBounds() const
    {
        return { 0, kToolbarH, getWidth(), getHeight() - kToolbarH - kVelLaneH };
    }
    juce::Rectangle<int> velLaneBounds() const
    {
        return { kKeysW, getHeight() - kVelLaneH, getWidth() - kKeysW, kVelLaneH };
    }
    juce::Rectangle<int> rowBounds(int rowIdx) const
    {
        return { kKeysW, noteAreaBounds().getY() + rowIdx * kRowH, getWidth() - kKeysW, kRowH };
    }

    /** Visible pitch rows top-to-bottom: normally a window around
        scrollPitch; folded = only pitches that have notes. */
    std::vector<int> visibleRows(const engine::ClipModel& clip) const
    {
        std::vector<int> rows;
        if (foldBtn.getToggleState())
        {
            std::set<int> used;
            for (const auto& n : clip.notes) used.insert(n.pitch);
            for (auto it = used.rbegin(); it != used.rend(); ++it) rows.push_back(*it);
            if (rows.empty()) rows.push_back(60);
        }
        else
        {
            const int visible = noteAreaBounds().getHeight() / kRowH;
            for (int p = scrollPitch; p > scrollPitch - visible && p >= 0; --p)
                if (p <= 127) rows.push_back(p);
        }
        return rows;
    }

    juce::Rectangle<int> noteRect(const engine::ClipModel&, const engine::NoteModel& n,
                                  const std::vector<int>& rows) const
    {
        int rowIdx = -1;
        for (int r = 0; r < (int) rows.size(); ++r)
            if (rows[(size_t) r] == n.pitch) rowIdx = r;
        if (rowIdx < 0) return {};
        const int x = kKeysW + (int) ((double) n.start / tb.samplesPerPixel);
        const int w = std::max(6, (int) ((double) n.length / tb.samplesPerPixel));
        return { x, noteAreaBounds().getY() + rowIdx * kRowH, w, kRowH - 1 };
    }

    juce::Rectangle<int> velRect(const engine::ClipModel&, const engine::NoteModel& n) const
    {
        const auto lane = velLaneBounds();
        const int x = kKeysW + (int) ((double) n.start / tb.samplesPerPixel);
        const int h = (int) (lane.getHeight() * n.velocity / 127.0);
        return { x, lane.getBottom() - h, 5, h };
    }

    int64_t xToClipSample(int x) const
    {
        return std::max<int64_t>(0, (int64_t) ((x - kKeysW) * tb.samplesPerPixel));
    }

    // ---- helpers ----------------------------------------------------------------

    const engine::ClipModel* findClip() const
    {
        for (const auto& t : state.model.tracks)
            if (t.id == trackId_)
                for (const auto& c : t.clips)
                    if (c.id == clipId_) return &c;
        return nullptr;
    }

    void syncTempo()
    {
        const auto settings = state.project.settingsVar();
        tb.tempoBpm = (double) settings.getProperty("tempo", 120.0);
        tb.sampleRate = state.model.sampleRate;
    }

    static bool isBlackKey(int pitch)
    {
        const int pc = pitch % 12;
        return pc == 1 || pc == 3 || pc == 6 || pc == 8 || pc == 10;
    }

    bool pitchInScale(int pitch) const
    {
        static const int major[] = { 0, 2, 4, 5, 7, 9, 11 };
        static const int minor[] = { 0, 2, 3, 5, 7, 8, 10 };
        static const int pentMaj[] = { 0, 2, 4, 7, 9 };
        static const int pentMin[] = { 0, 3, 5, 7, 10 };
        const int root = rootBox.getSelectedId() - 1;
        const int pc = ((pitch - root) % 12 + 12) % 12;
        switch (scaleBox.getSelectedId())
        {
            case 2: return std::find(std::begin(major), std::end(major), pc) != std::end(major);
            case 3: return std::find(std::begin(minor), std::end(minor), pc) != std::end(minor);
            case 4: return std::find(std::begin(pentMaj), std::end(pentMaj), pc) != std::end(pentMaj);
            case 5: return std::find(std::begin(pentMin), std::end(pentMin), pc) != std::end(pentMin);
            default: return true;
        }
    }

    /** Quantize selected notes (all when none selected) to the grid with
        strength % (partial move toward the grid line — "humanized"). */
    void quantizeSelection()
    {
        const auto* clip = findClip();
        if (clip == nullptr) return;
        const double strength = strengthSlider.getValue() / 100.0;
        state.beginMixGesture(); // one undo step
        for (const auto& n : clip->notes)
        {
            if (!selection.empty() && selection.count(n.id) == 0) continue;
            const int64_t target = tb.snap(n.start);
            const auto moved = (double) n.start + ((double) target - (double) n.start) * strength;
            state.setNoteField(trackId_, clipId_, n.id, "start", std::max(0.0, moved));
        }
        state.endMixGesture();
    }

    void timerCallback() override
    {
        if (state.engine.transport().playing.load()) repaint(); // playhead later
    }

    AppState& state;
    Timebase tb;
    std::string trackId_, clipId_;
    std::set<std::string> selection;
    int scrollPitch = 84;

    Drag dragMode = Drag::None;
    std::string dragNote;
    engine::NoteModel dragOriginal;

    juce::TextButton quantizeBtn { "Quantize" }, foldBtn { "Fold" };
    juce::Slider strengthSlider;
    juce::ComboBox rootBox, scaleBox;
};

} // namespace daw::app
