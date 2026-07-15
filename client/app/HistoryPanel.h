// §7.2 version history browser: list of saves (manual + autosave), per-
// version track/clip diff summary against the current doc, restore-as-copy
// (seeds a NEW project server-side — history is never rewritten).
#pragma once

#include "AppState.h"
#include <juce_gui_basics/juce_gui_basics.h>

namespace daw::app
{

class HistoryPanel : public juce::Component
{
public:
    explicit HistoryPanel(AppState& s) : state(s)
    {
        addAndMakeVisible(list);
        list.setRowHeight(26);
        list.setModel(&model_);
        addAndMakeVisible(diffButton);
        addAndMakeVisible(restoreButton);
        addAndMakeVisible(detail);
        detail.setMultiLine(true);
        detail.setReadOnly(true);
        detail.setFont(juce::FontOptions(juce::Font::getDefaultMonospacedFontName(), 12.0f, 0));
        detail.setText("select a version, then Diff or Restore as copy");

        diffButton.onClick = [this] {
            if (const auto* v = selected())
                state.session.requestVersion(v->id);
        };
        restoreButton.onClick = [this] {
            if (const auto* v = selected())
                state.session.restoreAsCopy(v->id);
        };

        // borrow the session's version callbacks while the panel is open
        state.session.onVersions = [this](juce::var l) {
            versions.clear();
            if (auto* arr = l.getArray())
                for (const auto& v : *arr)
                    versions.push_back({
                        v.getProperty("id", "").toString(),
                        v.getProperty("name", "?").toString(),
                        v.getProperty("author", "?").toString(),
                        (int64_t) v.getProperty("timestamp", 0),
                    });
            std::reverse(versions.begin(), versions.end()); // newest first
            list.updateContent();
            list.repaint();
        };
        state.session.onVersionData = [this](juce::String id, crdt::Bytes data) {
            detail.setText("diff vs current (version " + id + "):\n\n"
                           + state.diffSummary(data));
        };
        state.session.onRestored = [this](juce::String projectId) {
            detail.setText("restored as a NEW project:\n\n    " + projectId
                           + "\n\nlaunch another client with that project id to open it.");
        };
        state.session.requestVersions();
        setSize(560, 420);
    }

    ~HistoryPanel() override
    {
        state.session.onVersions = nullptr;
        state.session.onVersionData = nullptr;
        state.session.onRestored = nullptr;
    }

    void resized() override
    {
        auto r = getLocalBounds().reduced(8);
        auto left = r.removeFromLeft(260);
        auto buttons = left.removeFromBottom(28);
        diffButton.setBounds(buttons.removeFromLeft(120));
        buttons.removeFromLeft(6);
        restoreButton.setBounds(buttons);
        left.removeFromBottom(6);
        list.setBounds(left);
        r.removeFromLeft(8);
        detail.setBounds(r);
    }

private:
    struct VersionRow
    {
        juce::String id, name, author;
        int64_t timestamp;
    };

    const VersionRow* selected() const
    {
        const int row = list.getSelectedRow();
        return row >= 0 && row < (int) versions.size() ? &versions[(size_t) row] : nullptr;
    }

    struct Model : juce::ListBoxModel
    {
        HistoryPanel& panel;
        explicit Model(HistoryPanel& p) : panel(p) {}
        int getNumRows() override { return (int) panel.versions.size(); }
        void paintListBoxItem(int row, juce::Graphics& g, int w, int h, bool sel) override
        {
            if (row < 0 || row >= (int) panel.versions.size()) return;
            const auto& v = panel.versions[(size_t) row];
            if (sel) g.fillAll(juce::Colour(0xff2f4f73));
            g.setColour(juce::Colours::white);
            g.setFont(juce::FontOptions(12.0f));
            g.drawText(v.name + "  —  " + v.author, 8, 0, w - 130, h,
                       juce::Justification::centredLeft);
            g.setColour(juce::Colours::white.withAlpha(0.6f));
            g.drawText(juce::Time((juce::int64) v.timestamp).toString(false, true, false),
                       w - 124, 0, 118, h, juce::Justification::centredRight);
        }
    };

    AppState& state;
    std::vector<VersionRow> versions;
    Model model_ { *this };
    juce::ListBox list;
    juce::TextButton diffButton { "Diff vs now" }, restoreButton { "Restore as copy" };
    juce::TextEditor detail;
};

} // namespace daw::app
