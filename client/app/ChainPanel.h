// P4 chain UI: the selected track's insert chain. Slot rows show status
// chips ("owned by X — not installed", "crashed — Restart", launching),
// param sliders bound live to the sandbox + CRDT, the native editor button
// (window lives in the sandbox process), add/remove, per-track Freeze, and
// a catalog Scan action.
#pragma once

#include "AppState.h"
#include <juce_gui_basics/juce_gui_basics.h>

namespace daw::app
{

class ChainPanel : public juce::Component
{
public:
    static constexpr int kWidth = 300;

    explicit ChainPanel(AppState& s) : state(s)
    {
        addAndMakeVisible(title);
        title.setJustificationType(juce::Justification::centredLeft);
        title.setFont(juce::FontOptions(14.0f, juce::Font::bold));

        addPluginButton.onClick = [this] { showAddMenu(); };
        scanButton.onClick = [this] { state.scanPlugins(); };
        freezeButton.setClickingTogglesState(true);
        freezeButton.onClick = [this] {
            if (!selectedTrack.empty())
                state.freezeTrack(selectedTrack, freezeButton.getToggleState());
        };
        for (auto* b : { &addPluginButton, &scanButton, &freezeButton })
            addAndMakeVisible(b);
        addAndMakeVisible(viewport);
        viewport.setViewedComponent(&slotList, false);
        viewport.setScrollBarsShown(true, false);
    }

    void setSelectedTrack(const std::string& trackId)
    {
        selectedTrack = trackId;
        refresh();
    }

    /** Rebuild rows from the current model (call on model changes). */
    void refresh()
    {
        rows.clear();
        slotList.removeAllChildren();
        const engine::TrackModel* track = nullptr;
        for (const auto& t : state.model.tracks)
            if (t.id == selectedTrack) track = &t;

        title.setText(track == nullptr ? "no track selected"
                                       : "chain — " + juce::String(track->id),
                      juce::dontSendNotification);
        freezeButton.setEnabled(track != nullptr);
        addPluginButton.setEnabled(track != nullptr);
        if (track == nullptr) { slotList.setSize(kWidth, 0); return; }
        freezeButton.setToggleState(!track->freeze.stemRef.empty() && track->freeze.manual,
                                    juce::dontSendNotification);

        int y = 0;
        for (const auto& slot : track->chain)
        {
            auto row = std::make_unique<SlotRow>(state, *this, track->id, slot);
            row->setBounds(0, y, kWidth - 14, row->preferredHeight());
            y += row->getHeight() + 4;
            slotList.addAndMakeVisible(row.get());
            rows.push_back(std::move(row));
        }
        slotList.setSize(kWidth - 14, y);
        resized();
    }

    void paint(juce::Graphics& g) override
    {
        g.fillAll(juce::Colour(0xff1a1e23));
        g.setColour(juce::Colour(0xff2c333c));
        g.fillRect(0, 0, 1, getHeight());
    }

    void resized() override
    {
        auto r = getLocalBounds().reduced(8);
        title.setBounds(r.removeFromTop(24));
        auto bottom = r.removeFromBottom(30);
        addPluginButton.setBounds(bottom.removeFromLeft(90));
        bottom.removeFromLeft(4);
        freezeButton.setBounds(bottom.removeFromLeft(80));
        bottom.removeFromLeft(4);
        scanButton.setBounds(bottom);
        r.removeFromTop(4);
        r.removeFromBottom(6);
        viewport.setBounds(r);
    }

private:
    // ---- one slot: chip + controls + up to 8 param sliders -------------------
    struct SlotRow : juce::Component
    {
        AppState& state;
        ChainPanel& panel;
        std::string trackId;
        engine::PluginSlotModel slot;
        PluginRuntime::SlotStatus status;
        juce::Label name;
        juce::TextButton editorBtn { "Editor" }, removeBtn { "x" }, restartBtn { "Restart" };
        std::vector<std::unique_ptr<juce::Slider>> sliders;
        std::vector<std::unique_ptr<juce::Label>> sliderLabels;

        SlotRow(AppState& s, ChainPanel& p, std::string tid, const engine::PluginSlotModel& sm)
            : state(s), panel(p), trackId(std::move(tid)), slot(sm),
              status(s.plugins.status(sm))
        {
            addAndMakeVisible(name);
            name.setFont(juce::FontOptions(12.0f, juce::Font::bold));
            name.setText(chipText(), juce::dontSendNotification);
            name.setColour(juce::Label::textColourId, chipColour());

            const bool lockedByPeer = state.session.isLockedByPeer(slot.id);
            if (status == PluginRuntime::SlotStatus::Running)
            {
                addAndMakeVisible(editorBtn);
                editorBtn.setEnabled(!lockedByPeer);
                editorBtn.onClick = [this] { state.openPluginEditor(trackId, slot.id); };
                buildSliders(lockedByPeer);
            }
            if (status == PluginRuntime::SlotStatus::Crashed)
            {
                addAndMakeVisible(restartBtn);
                restartBtn.setColour(juce::TextButton::buttonColourId, juce::Colours::darkred);
                restartBtn.onClick = [this] { state.restartPlugin(slot.id); };
            }
            addAndMakeVisible(removeBtn);
            removeBtn.onClick = [this] { state.removePlugin(trackId, slot.id); };
        }

        void buildSliders(bool lockedByPeer)
        {
            auto* proxy = state.plugins.proxy(slot.id);
            if (proxy == nullptr) return;
            if (auto* params = proxy->paramsInfo().getArray())
                for (int i = 0; i < params->size() && i < 8; ++i)
                {
                    const auto& info = (*params)[i];
                    const int index = (int) info.getProperty("index", i);
                    auto label = std::make_unique<juce::Label>();
                    label->setText(info.getProperty("name", "?").toString(),
                                   juce::dontSendNotification);
                    label->setFont(juce::FontOptions(10.0f));
                    addAndMakeVisible(label.get());
                    sliderLabels.push_back(std::move(label));

                    auto slider = std::make_unique<juce::Slider>(
                        juce::Slider::LinearHorizontal, juce::Slider::NoTextBox);
                    slider->setRange(0.0, 1.0);
                    const auto it = slot.params.find(index);
                    slider->setValue(it != slot.params.end()
                                         ? it->second
                                         : (double) info.getProperty("value", 0.0),
                                     juce::dontSendNotification);
                    slider->setEnabled(!lockedByPeer);
                    slider->onValueChange = [this, index, s = slider.get()] {
                        state.setPluginParamGesture(trackId, slot.id, index, s->getValue());
                    };
                    addAndMakeVisible(slider.get());
                    sliders.push_back(std::move(slider));
                }
        }

        juce::String chipText() const
        {
            const auto base = juce::String(slot.name);
            switch (status)
            {
                case PluginRuntime::SlotStatus::NotInstalled:
                    return base + " — owned by " + juce::String(slot.ownerUserId)
                           + ", not installed"
                           + (state.model.tracks.size() ? "" : "")
                           + (slotStemmed() ? " (hearing stem)" : " (dry)");
                case PluginRuntime::SlotStatus::Launching: return base + " — launching…";
                case PluginRuntime::SlotStatus::Crashed: return base + " — crashed";
                default: return base;
            }
        }

        bool slotStemmed() const
        {
            for (const auto& t : state.model.tracks)
                if (t.id == trackId) return !t.freeze.stemRef.empty();
            return false;
        }

        juce::Colour chipColour() const
        {
            switch (status)
            {
                case PluginRuntime::SlotStatus::NotInstalled: return juce::Colours::orange;
                case PluginRuntime::SlotStatus::Crashed: return juce::Colours::red;
                case PluginRuntime::SlotStatus::Launching: return juce::Colours::grey;
                default: return juce::Colours::white.withAlpha(0.9f);
            }
        }

        int preferredHeight() const
        {
            return 26 + (int) sliders.size() * 22
                   + (status == PluginRuntime::SlotStatus::Crashed ? 26 : 0);
        }

        void paint(juce::Graphics& g) override
        {
            g.setColour(juce::Colour(0xff232930));
            g.fillRoundedRectangle(getLocalBounds().toFloat(), 4.0f);
            if (state.session.isLockedByPeer(slot.id))
            {
                g.setColour(juce::Colours::orange);
                g.drawRoundedRectangle(getLocalBounds().toFloat().reduced(0.5f), 4.0f, 1.5f);
            }
        }

        void resized() override
        {
            auto r = getLocalBounds().reduced(6, 3);
            auto top = r.removeFromTop(20);
            removeBtn.setBounds(top.removeFromRight(20));
            if (editorBtn.isVisible())
            {
                top.removeFromRight(4);
                editorBtn.setBounds(top.removeFromRight(54));
            }
            name.setBounds(top);
            if (restartBtn.isVisible())
                restartBtn.setBounds(r.removeFromTop(24).reduced(40, 1));
            for (size_t i = 0; i < sliders.size(); ++i)
            {
                auto line = r.removeFromTop(22);
                sliderLabels[i]->setBounds(line.removeFromLeft(90));
                sliders[i]->setBounds(line);
            }
        }
    };

    void showAddMenu()
    {
        juce::PopupMenu menu;
        const auto& list = state.catalog.plugins();
        if (list.empty())
            menu.addItem(1, "(catalog empty — run Scan)", false);
        for (size_t i = 0; i < list.size(); ++i)
            menu.addItem((int) i + 2, list[i].name + "  (" + list[i].vendor + ")");
        menu.showMenuAsync(juce::PopupMenu::Options().withTargetComponent(addPluginButton),
            [this](int choice) {
                if (choice >= 2 && !selectedTrack.empty())
                    state.addPlugin(selectedTrack, state.catalog.plugins()[(size_t) choice - 2]);
            });
    }

    AppState& state;
    std::string selectedTrack;
    juce::Label title;
    juce::TextButton addPluginButton { "+ Plugin" }, scanButton { "Scan" },
                     freezeButton { "Freeze" };
    juce::Viewport viewport;
    juce::Component slotList;
    std::vector<std::unique_ptr<SlotRow>> rows;
};

} // namespace daw::app
