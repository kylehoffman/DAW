// §9 settings UI, both scopes side by side:
//   PROJECT settings (synced to everyone via the CRDT doc): tempo, track
//   soft cap (§8), autosave knobs (§7.2)
//   SYSTEM settings (this machine only, local JSON): undo depth, monitor
//   default
#pragma once

#include "AppState.h"
#include <juce_gui_basics/juce_gui_basics.h>

namespace daw::app
{

class SettingsPanel : public juce::Component
{
public:
    explicit SettingsPanel(AppState& s) : state(s)
    {
        const auto settings = state.project.settingsVar();
        addRow(projectHeader, "PROJECT (synced to all collaborators)");
        addField(tempo, "tempo (BPM)", settings.getProperty("tempo", 120.0));
        addField(trackCap, "track soft cap (warn above)", settings.getProperty("trackSoftCap", 64.0));
        addField(autosaveMin, "autosave every (minutes)", settings.getProperty("autosaveMinutes", 5.0));
        addField(autosaveEdits, "autosave every (edits)", settings.getProperty("autosaveEdits", 20.0));
        addRow(systemHeader, "THIS MACHINE ONLY");
        addField(undoDepth, "undo depth (restart to apply)", state.config.get("undoDepth", 512.0));
        // sync server home (always-on VM / tailnet address); applied on relaunch
        addTextField(serverHost, "server host (relaunch to apply)",
                     state.config.serverHost());
        addField(serverPort, "server port", (double) state.config.serverPort());

        // buffer size: the device's real available sizes, applied LIVE so
        // latency can be auditioned with an instrument plugged in
        bufferLabel.setText("audio buffer size", juce::dontSendNotification);
        bufferLabel.setFont(juce::FontOptions(12.0f));
        addAndMakeVisible(bufferLabel);
        addAndMakeVisible(bufferCombo);
        refreshBufferCombo();
        bufferCombo.onChange = [this] {
            const int requested = bufferCombo.getSelectedId();
            if (requested <= 0) return;
            const int granted = state.setBufferSize(requested);
            refreshBufferCombo(); // device may round; re-read reality
            latencyReadout.setText(latencyText(), juce::dontSendNotification);
            juce::ignoreUnused(granted);
        };
        latencyReadout.setText(latencyText(), juce::dontSendNotification);
        latencyReadout.setFont(juce::FontOptions(11.0f));
        latencyReadout.setColour(juce::Label::textColourId, juce::Colours::white.withAlpha(0.6f));
        addAndMakeVisible(latencyReadout);

        apply.onClick = [this] { applyAll(); };
        addAndMakeVisible(apply);
        setSize(400, 330);
    }

    void resized() override
    {
        auto r = getLocalBounds().reduced(10);
        auto place = [&](juce::Component& c, int h = 24) {
            c.setBounds(r.removeFromTop(h));
            r.removeFromTop(6);
        };
        place(projectHeader, 18);
        for (auto* f : { &tempo, &trackCap, &autosaveMin, &autosaveEdits }) place(f->row);
        place(systemHeader, 18);
        place(undoDepth.row);
        place(serverHost.row);
        place(serverPort.row);
        {
            auto row = r.removeFromTop(24);
            bufferLabel.setBounds(row.removeFromLeft(220));
            bufferCombo.setBounds(row.removeFromLeft(160));
            r.removeFromTop(6);
        }
        place(latencyReadout, 18);
        apply.setBounds(r.removeFromTop(28).removeFromRight(100));
    }

private:
    struct Field
    {
        juce::Component row;
        juce::Label label;
        juce::TextEditor value;
    };

    void addRow(juce::Label& l, const juce::String& text)
    {
        l.setText(text, juce::dontSendNotification);
        l.setFont(juce::FontOptions(11.0f, juce::Font::bold));
        l.setColour(juce::Label::textColourId, juce::Colours::white.withAlpha(0.6f));
        addAndMakeVisible(l);
    }

    void addField(Field& f, const juce::String& name, const juce::var& initial)
    {
        addTextField(f, name,
                     juce::String((double) initial, 2).trimCharactersAtEnd("0").trimCharactersAtEnd("."));
        f.value.setInputRestrictions(10, "0123456789.");
    }

    void addTextField(Field& f, const juce::String& name, const juce::String& initial)
    {
        f.label.setText(name, juce::dontSendNotification);
        f.label.setFont(juce::FontOptions(12.0f));
        f.value.setText(initial);
        f.row.addAndMakeVisible(f.label);
        f.row.addAndMakeVisible(f.value);
        f.label.setBounds(0, 0, 220, 24);
        f.value.setBounds(224, 0, 150, 24);
        f.row.setSize(380, 24);
        addAndMakeVisible(f.row);
    }

    void refreshBufferCombo()
    {
        bufferCombo.clear(juce::dontSendNotification);
        auto* dev = state.deviceManager.getCurrentAudioDevice();
        const double sr = dev != nullptr ? dev->getCurrentSampleRate() : 48000.0;
        const int current = dev != nullptr ? dev->getCurrentBufferSizeSamples() : 0;
        for (const int n : state.availableBufferSizes())
            bufferCombo.addItem(juce::String(n) + " samples ("
                                    + juce::String(1000.0 * n / sr, 1) + " ms)", n);
        if (current > 0) bufferCombo.setSelectedId(current, juce::dontSendNotification);
    }

    juce::String latencyText() const
    {
        auto* dev = state.deviceManager.getCurrentAudioDevice();
        if (dev == nullptr) return "no audio device";
        const double sr = dev->getCurrentSampleRate();
        const int rt = dev->getInputLatencyInSamples() + dev->getOutputLatencyInSamples();
        return "reported round-trip: " + juce::String(1000.0 * rt / sr, 2) + " ms";
    }

    void applyAll()
    {
        // project scope: LWW registers in the synced doc
        state.project.setSetting("tempo", tempo.value.getText().getDoubleValue());
        state.project.setSetting("trackSoftCap", trackCap.value.getText().getDoubleValue());
        state.project.setSetting("autosaveMinutes", autosaveMin.value.getText().getDoubleValue());
        state.project.setSetting("autosaveEdits", autosaveEdits.value.getText().getDoubleValue());
        state.session.flushLocal();
        // system scope: local JSON (buffer size already applied+saved live)
        state.config.set("undoDepth", undoDepth.value.getText().getDoubleValue());
        state.config.set("serverHost", serverHost.value.getText().trim());
        state.config.set("serverPort", serverPort.value.getText().getDoubleValue());
        if (auto* dw = findParentComponentOfClass<juce::DialogWindow>())
            dw->closeButtonPressed();
    }

    AppState& state;
    juce::Label projectHeader, systemHeader;
    Field tempo, trackCap, autosaveMin, autosaveEdits, undoDepth, serverHost, serverPort;
    juce::Label bufferLabel, latencyReadout;
    juce::ComboBox bufferCombo;
    juce::TextButton apply { "Apply" };
};

} // namespace daw::app
