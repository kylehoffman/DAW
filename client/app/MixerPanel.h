// U3 mixer: docked channel strips over the existing engine (buses/sends are
// U4). Strip layout follows the §4 convention top-to-bottom: color/name →
// insert-chain summary → pan → fader + meter → M/S. One op path with the
// track headers: everything routes through the same AppState methods, so
// undo/locks/sync behave identically from either surface.
//
// Meters: the engine holds post-fader peak atomics (single RT writer); this
// panel consumes them on a 30 Hz timer and applies UI-side decay.
#pragma once

#include "AppState.h"
#include <juce_gui_basics/juce_gui_basics.h>

namespace daw::app
{

class MixerPanel : public juce::Component,
                   private juce::Timer
{
public:
    static constexpr int kStripW = 84;
    static constexpr int kPanelH = 250;

    std::function<void(const std::string&)> onTrackSelected;

    explicit MixerPanel(AppState& s) : state(s)
    {
        startTimerHz(30);
        meterLevels.resize(engine::Engine::kMaxMeterTracks + 1, 0.0f);

        addBusBtn.onClick = [this] {
            state.addBusTrack("Bus " + juce::String(countKind(engine::TrackKind::Bus) + 1), "bus");
        };
        addRetBtn.onClick = [this] {
            state.addBusTrack("Return " + juce::String(countKind(engine::TrackKind::Return) + 1),
                              "return");
        };
        for (auto* b : { &addBusBtn, &addRetBtn })
        {
            b->setWantsKeyboardFocus(false);
            addAndMakeVisible(b);
        }
    }

    void resized() override
    {
        // the add buttons live at the bottom of the pinned master strip
        const int x = getWidth() - kStripW;
        addBusBtn.setBounds(x + 6, kPanelH - 46, kStripW - 12, 18);
        addRetBtn.setBounds(x + 6, kPanelH - 24, kStripW - 12, 18);
    }

    int countKind(engine::TrackKind k) const
    {
        int n = 0;
        for (const auto& t : state.model.tracks) n += t.kind == k ? 1 : 0;
        return n;
    }

    void paint(juce::Graphics& g) override
    {
        g.fillAll(juce::Colour(0xff171a1e));
        int x = 0;
        int index = 0;
        for (const auto& t : state.model.tracks)
        {
            paintStrip(g, t, x, index);
            x += kStripW;
            ++index;
        }
        paintMasterStrip(g, getWidth() - kStripW);
    }

    // ---- interaction ---------------------------------------------------------

    void mouseDown(const juce::MouseEvent& e) override
    {
        // master strip is pinned right
        if (e.x >= getWidth() - kStripW)
        {
            if (faderRect(getWidth() - kStripW).contains(e.getPosition()))
            {
                gesture = Gesture::MasterFader;
                if (e.getNumberOfClicks() == 2) state.setMasterGain(0.0);
            }
            return;
        }
        const int index = e.x / kStripW;
        if (index < 0 || index >= (int) state.model.tracks.size()) return;
        const auto& t = state.model.tracks[(size_t) index];
        const int x = index * kStripW;

        state.selectTrack(t.id);
        if (onTrackSelected) onTrackSelected(t.id);

        if (muteRect(x).contains(e.getPosition())) { state.setTrackMute(t.id, !t.mute); return; }
        if (soloRect(x).contains(e.getPosition())) { state.setTrackSolo(t.id, !t.solo); return; }
        if (chainRect(x).contains(e.getPosition())) return; // selection opens ChainPanel

        // U4: output routing popup (Master + every bus except self)
        if (t.kind != engine::TrackKind::Return && outRect(x).contains(e.getPosition()))
        {
            juce::PopupMenu menu;
            menu.addItem("Master", [this, tid = t.id] { state.setTrackOutput(tid, ""); });
            for (const auto& b : state.model.tracks)
                if (b.kind == engine::TrackKind::Bus && b.id != t.id)
                    menu.addItem(juce::String(b.name.empty() ? b.id : b.name),
                                 [this, tid = t.id, bid = b.id] { state.setTrackOutput(tid, bid); });
            menu.showMenuAsync(juce::PopupMenu::Options().withTargetComponent(this));
            return;
        }

        // U4: send-level bars (drag horizontally)
        if (t.kind == engine::TrackKind::Audio)
        {
            const auto returns = returnTracks();
            for (int i = 0; i < (int) returns.size() && i < 2; ++i)
                if (sendRect(x, i).contains(e.getPosition()))
                {
                    gesture = Gesture::Send;
                    gestureTrack = t.id;
                    gestureX = x;
                    gestureSendReturn = returns[(size_t) i]->id;
                    gestureSendRow = i;
                    state.beginMixGesture();
                    return;
                }
        }
        if (panRect(x).contains(e.getPosition()) || faderRect(x).contains(e.getPosition()))
        {
            gesture = panRect(x).contains(e.getPosition()) ? Gesture::Pan : Gesture::Fader;
            gestureTrack = t.id;
            gestureX = x;
            gestureGain = t.gainDb;
            gesturePan = t.pan;
            state.beginMixGesture();
            if (e.getNumberOfClicks() == 2)
                state.setTrackGainPan(t.id, gesture == Gesture::Fader ? 0.0 : t.gainDb,
                                      gesture == Gesture::Pan ? 0.0 : t.pan);
        }
    }

    void mouseDrag(const juce::MouseEvent& e) override
    {
        switch (gesture)
        {
            case Gesture::Fader:
            {
                const auto fr = faderRect(gestureX);
                const double norm = juce::jlimit(0.0, 1.0,
                    1.0 - (e.y - fr.getY()) / (double) fr.getHeight());
                state.setTrackGainPan(gestureTrack,
                                      juce::jmap(norm, 0.0, 1.0, -60.0, 6.0), gesturePan);
                return;
            }
            case Gesture::Pan:
            {
                const auto pr = panRect(gestureX);
                const double norm = juce::jlimit(0.0, 1.0,
                    (e.x - pr.getX()) / (double) pr.getWidth());
                state.setTrackGainPan(gestureTrack, gestureGain, norm * 2.0 - 1.0);
                return;
            }
            case Gesture::MasterFader:
            {
                const auto fr = faderRect(getWidth() - kStripW);
                const double norm = juce::jlimit(0.0, 1.0,
                    1.0 - (e.y - fr.getY()) / (double) fr.getHeight());
                state.setMasterGain(juce::jmap(norm, 0.0, 1.0, -60.0, 6.0));
                return;
            }
            case Gesture::Send:
            {
                const auto r = sendRect(gestureX, gestureSendRow);
                const double norm = juce::jlimit(0.0, 1.0,
                    (e.x - r.getX()) / (double) r.getWidth());
                state.setSendLevel(gestureTrack, gestureSendReturn,
                                   juce::jmap(norm, 0.0, 1.0, -60.0, 6.0));
                return;
            }
            default: return;
        }
    }

    void mouseUp(const juce::MouseEvent&) override
    {
        if (gesture == Gesture::Fader || gesture == Gesture::Pan || gesture == Gesture::Send)
            state.endMixGesture();
        gesture = Gesture::None;
    }

private:
    enum class Gesture { None, Fader, Pan, MasterFader, Send };

    // strip-relative geometry (x = strip left edge)
    juce::Rectangle<int> nameRect(int x) const { return { x + 4, 4, kStripW - 8, 16 }; }
    juce::Rectangle<int> chainRect(int x) const { return { x + 4, 21, kStripW - 8, 13 }; }
    juce::Rectangle<int> outRect(int x) const { return { x + 4, 35, kStripW - 8, 13 }; }
    juce::Rectangle<int> panRect(int x) const { return { x + 8, 51, kStripW - 16, 10 }; }
    juce::Rectangle<int> faderRect(int x) const { return { x + 10, 66, 22, kPanelH - 128 }; }
    juce::Rectangle<int> meterRect(int x) const { return { x + 40, 66, 10, kPanelH - 128 }; }
    juce::Rectangle<int> sendRect(int x, int i) const // up to 2 return sends shown
    {
        return { x + 4, kPanelH - 54 + i * 14, kStripW - 8, 12 };
    }
    juce::Rectangle<int> muteRect(int x) const { return { x + 8, kPanelH - 22, 26, 16 }; }
    juce::Rectangle<int> soloRect(int x) const { return { x + 40, kPanelH - 22, 26, 16 }; }

    /** Return tracks in model order (send slots map onto these). */
    std::vector<const engine::TrackModel*> returnTracks() const
    {
        std::vector<const engine::TrackModel*> v;
        for (const auto& t : state.model.tracks)
            if (t.kind == engine::TrackKind::Return) v.push_back(&t);
        return v;
    }

    const engine::TrackModel* findTrack(const std::string& id) const
    {
        for (const auto& t : state.model.tracks)
            if (t.id == id) return &t;
        return nullptr;
    }

    juce::Colour trackColour(const engine::TrackModel& t) const
    {
        if (t.colorHex.size() == 7 && t.colorHex[0] == '#')
            return juce::Colour::fromString("ff" + juce::String(t.colorHex).substring(1));
        return juce::Colour(0xff3f6ea5);
    }

    void paintStrip(juce::Graphics& g, const engine::TrackModel& t, int x, int index)
    {
        const bool selected = state.selectedTrack() == t.id;
        g.setColour(selected ? juce::Colour(0xff232a33) : juce::Colour(0xff1c2025));
        g.fillRect(x, 0, kStripW - 1, getHeight());
        g.setColour(trackColour(t));
        g.fillRect(x, 0, kStripW - 1, 3);

        g.setColour(juce::Colours::white.withAlpha(selected ? 1.0f : 0.75f));
        g.setFont(juce::FontOptions(11.0f, selected ? juce::Font::bold : 0));
        g.drawText(t.name.empty() ? t.id : t.name, nameRect(x),
                   juce::Justification::centred);

        // insert-chain summary: "2 fx" (click the strip to edit in ChainPanel)
        g.setColour(juce::Colours::white.withAlpha(0.45f));
        g.setFont(juce::FontOptions(9.5f));
        g.drawText(t.chain.empty() ? "—"
                                   : juce::String((int) t.chain.size()) + " fx"
                                         + (!t.freeze.stemRef.empty() ? " ❄" : ""),
                   chainRect(x), juce::Justification::centred);

        // U4 output routing (returns always feed master; buses may nest)
        if (t.kind != engine::TrackKind::Return)
        {
            const auto* target = t.output.empty() ? nullptr : findTrack(t.output);
            g.setColour(juce::Colour(0xff8fb4d0).withAlpha(0.8f));
            g.setFont(juce::FontOptions(9.0f));
            g.drawText("→ " + (target != nullptr
                                   ? juce::String(target->name.empty() ? target->id : target->name)
                                   : juce::String("Master")),
                       outRect(x), juce::Justification::centred);
        }

        // U4 sends: one mini level bar per return (first two returns)
        if (t.kind == engine::TrackKind::Audio)
        {
            const auto returns = returnTracks();
            for (int i = 0; i < (int) returns.size() && i < 2; ++i)
            {
                const auto r = sendRect(x, i);
                const engine::SendModel* send = nullptr;
                for (const auto& s : t.sends)
                    if (s.returnId == returns[(size_t) i]->id) send = &s;
                g.setColour(juce::Colour(0xff10131a));
                g.fillRoundedRectangle(r.toFloat(), 2.0f);
                if (send != nullptr)
                {
                    const float norm = juce::jmap(juce::jlimit(-60.0f, 6.0f, send->levelDb),
                                                  -60.0f, 6.0f, 0.0f, 1.0f);
                    g.setColour(trackColour(*returns[(size_t) i]).withAlpha(0.8f));
                    g.fillRoundedRectangle(r.toFloat().withWidth(
                        std::max(2.0f, norm * r.getWidth())), 2.0f);
                }
                g.setColour(juce::Colours::white.withAlpha(0.5f));
                g.setFont(juce::FontOptions(8.0f));
                g.drawText(juce::String(returns[(size_t) i]->name.empty()
                               ? returns[(size_t) i]->id : returns[(size_t) i]->name).substring(0, 8),
                           r, juce::Justification::centredLeft);
            }
        }

        // pan
        const auto pr = panRect(x);
        g.setColour(juce::Colour(0xff10131a));
        g.fillRoundedRectangle(pr.toFloat(), 3.0f);
        g.setColour(juce::Colours::white.withAlpha(0.15f));
        g.fillRect(pr.getCentreX(), pr.getY() + 2, 1, pr.getHeight() - 4);
        const float px = pr.getX() + (t.pan * 0.5f + 0.5f) * pr.getWidth();
        g.setColour(juce::Colours::white.withAlpha(0.8f));
        g.fillRoundedRectangle(px - 2.0f, (float) pr.getY(), 4.0f, (float) pr.getHeight(), 2.0f);

        paintFader(g, faderRect(x), t.gainDb, trackColour(t));
        paintMeter(g, meterRect(x), meterLevels[(size_t) juce::jmin(index,
                       engine::Engine::kMaxMeterTracks - 1)]);

        // M / S
        g.setColour(t.mute ? juce::Colour(0xffd0a02b) : juce::Colour(0xff33393f));
        g.fillRoundedRectangle(muteRect(x).toFloat(), 3.0f);
        g.setColour(t.solo ? juce::Colour(0xff2b9ed0) : juce::Colour(0xff33393f));
        g.fillRoundedRectangle(soloRect(x).toFloat(), 3.0f);
        g.setFont(juce::FontOptions(10.0f, juce::Font::bold));
        g.setColour(t.mute ? juce::Colours::black : juce::Colours::white.withAlpha(0.7f));
        g.drawText("M", muteRect(x), juce::Justification::centred);
        g.setColour(t.solo ? juce::Colours::black : juce::Colours::white.withAlpha(0.7f));
        g.drawText("S", soloRect(x), juce::Justification::centred);
    }

    void paintMasterStrip(juce::Graphics& g, int x)
    {
        g.setColour(juce::Colour(0xff20242a));
        g.fillRect(x, 0, kStripW, getHeight());
        g.setColour(juce::Colours::white);
        g.fillRect(x, 0, kStripW, 3);
        g.setColour(juce::Colours::white.withAlpha(0.85f));
        g.setFont(juce::FontOptions(11.0f, juce::Font::bold));
        g.drawText("MASTER", nameRect(x), juce::Justification::centred);
        paintFader(g, faderRect(x), state.model.masterGainDb, juce::Colours::white);
        paintMeter(g, meterRect(x), meterLevels.back());
    }

    void paintFader(juce::Graphics& g, juce::Rectangle<int> fr, float gainDb, juce::Colour c)
    {
        g.setColour(juce::Colour(0xff10131a));
        g.fillRoundedRectangle(fr.toFloat(), 3.0f);
        const float norm = juce::jmap(juce::jlimit(-60.0f, 6.0f, gainDb), -60.0f, 6.0f, 0.0f, 1.0f);
        const float knobY = fr.getBottom() - norm * fr.getHeight();
        g.setColour(c.withAlpha(0.35f));
        g.fillRoundedRectangle((float) fr.getX(), knobY, (float) fr.getWidth(),
                               fr.getBottom() - knobY, 3.0f);
        g.setColour(juce::Colours::white.withAlpha(0.9f));
        g.fillRoundedRectangle((float) fr.getX() - 2, knobY - 3, (float) fr.getWidth() + 4, 6.0f, 3.0f);
        g.setColour(juce::Colours::white.withAlpha(0.5f));
        g.setFont(juce::FontOptions(8.5f));
        g.drawText(juce::String(gainDb, 1), fr.withY(fr.getBottom() + 2).withHeight(10),
                   juce::Justification::centred);
    }

    void paintMeter(juce::Graphics& g, juce::Rectangle<int> mr, float level)
    {
        g.setColour(juce::Colour(0xff10131a));
        g.fillRect(mr);
        const float db = juce::Decibels::gainToDecibels(level, -60.0f);
        const float norm = juce::jmap(juce::jlimit(-60.0f, 6.0f, db), -60.0f, 6.0f, 0.0f, 1.0f);
        const int h = (int) (norm * mr.getHeight());
        auto bar = mr.withTop(mr.getBottom() - h);
        g.setColour(db > 0.0f ? juce::Colours::red
                    : db > -12.0f ? juce::Colour(0xffd0a02b) : juce::Colour(0xff3cb44b));
        g.fillRect(bar);
    }

    void timerCallback() override
    {
        // consume engine peak-holds; decay for a smooth fall
        bool any = false;
        for (int i = 0; i < (int) state.model.tracks.size()
                        && i < engine::Engine::kMaxMeterTracks; ++i)
        {
            const float peak = state.engine.consumeTrackPeak(i);
            auto& lvl = meterLevels[(size_t) i];
            lvl = juce::jmax(peak, lvl * 0.82f);
            any = any || lvl > 1.0e-4f;
        }
        auto& master = meterLevels.back();
        master = juce::jmax(state.engine.consumeMasterPeak(), master * 0.82f);
        if (any || master > 1.0e-4f || isMouseButtonDown()) repaint();
    }

    AppState& state;
    std::vector<float> meterLevels; // [tracks..., master]
    Gesture gesture = Gesture::None;
    std::string gestureTrack, gestureSendReturn;
    int gestureX = 0, gestureSendRow = 0;
    double gestureGain = 0.0, gesturePan = 0.0;
    juce::TextButton addBusBtn { "+ Bus" }, addRetBtn { "+ Return" };
};

} // namespace daw::app
