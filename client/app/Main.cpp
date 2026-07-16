// P1 walking-skeleton DAW client: live-collaborative arrangement over the
// sync server, local audio playback through the C1 snapshot engine.
//
// Usage: daw_client [userId] [host] [port] [projectId]
// Run two instances (different userIds) against one server to collaborate.

#include "AppState.h"
#include "ArrangementView.h"
#include "ChainPanel.h"
#include "HistoryPanel.h"
#include "MixerPanel.h"
#include "PianoRollPanel.h"
#include "SettingsPanel.h"
#include <juce_gui_extra/juce_gui_extra.h>

namespace daw::app
{

class MainComponent : public juce::Component,
                      private juce::Timer
{
public:
    MainComponent(const juce::String& userId, const juce::String& host, int port,
                  const juce::String& projectId)
        : state(userId), arrangement(state), chainPanel(state), mixer(state),
          pianoRoll(state)
    {
        state.onModelChanged = [this] {
            arrangement.repaint();
            chainPanel.refresh();
            mixer.repaint();
            refreshStatus();
        };
        arrangement.onTrackSelected = [this](const std::string& trackId) {
            chainPanel.setSelectedTrack(trackId);
        };
        mixer.onTrackSelected = [this](const std::string& trackId) {
            chainPanel.setSelectedTrack(trackId);
            arrangement.repaint();
        };
        arrangement.onOpenMidiClip = [this](const std::string& trackId,
                                            const std::string& clipId) {
            pianoRoll.setClip(trackId, clipId);
            setBottomPanel(&pianoRoll); // shares the dock with the mixer
        };
        state.onToast = [this](const juce::String& msg) {
            toastText = msg;
            toastUntil = juce::Time::getMillisecondCounter() + 3500;
            refreshStatus();
            startTimer(500); // clears the toast when it expires
        };
        setWantsKeyboardFocus(true);

        playButton.onClick = [this] {
            auto& t = state.engine.transport();
            t.playing = !t.playing.load();
            playButton.setButtonText(t.playing.load() ? "Stop" : "Play");
        };
        rewindButton.onClick = [this] { state.engine.transport().seek(0); arrangement.repaint(); };
        addTrackButton.onClick = [this] { // U5: audio or instrument
            juce::PopupMenu menu;
            menu.addItem("Audio track", [this] {
                state.addTrack("Track " + juce::String((int) state.model.tracks.size() + 1));
            });
            menu.addItem("Instrument track (MIDI)", [this] {
                state.addInstrumentTrack("Keys " + juce::String((int) state.model.tracks.size() + 1));
            });
            menu.showMenuAsync(juce::PopupMenu::Options().withTargetComponent(&addTrackButton));
        };
        recordButton.onClick = [this] {
            if (state.isRecording())
            {
                state.stopRecording();
                recordButton.setButtonText("Rec");
                recordButton.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff444444));
            }
            else if (state.startRecording()) // captures ALL armed tracks (U2)
            {
                recordButton.setButtonText("Stop");
                recordButton.setColour(juce::TextButton::buttonColourId, juce::Colours::darkred);
            }
        };
        saveButton.onClick = [this] { state.performSave(); };
        historyButton.onClick = [this] { showHistory(); };
        settingsButton.onClick = [this] {
            juce::DialogWindow::LaunchOptions opts;
            opts.content.setOwned(new SettingsPanel(state));
            opts.dialogTitle = "Settings";
            opts.dialogBackgroundColour = juce::Colour(0xff1a1e23);
            opts.launchAsync();
        };

        for (auto* b : { &playButton, &rewindButton, &addTrackButton,
                         &recordButton, &saveButton, &historyButton, &settingsButton })
        {
            b->setWantsKeyboardFocus(false); // space must reach keyPressed, not buttons
            addAndMakeVisible(b);
        }
        mixerButton.setClickingTogglesState(true);
        mixerButton.onClick = [this] { setMixerVisible(mixerButton.getToggleState()); };
        mixerButton.setWantsKeyboardFocus(false);
        addAndMakeVisible(mixerButton);

        addAndMakeVisible(status);
        addAndMakeVisible(arrangement);
        addAndMakeVisible(chainPanel);
        addChildComponent(mixer);     // bottom dock, toggled (X / button)
        addChildComponent(pianoRoll); // bottom dock, opened from MIDI clips
        status.setJustificationType(juce::Justification::centredRight);
        setSize(1100, 620);

        if (state.connect(host, port, projectId))
            statusText = "connected to " + host + ":" + juce::String(port) + " as " + userId;
        else
            statusText = "OFFLINE (server unreachable) — edits will sync on restart";
        refreshStatus();
    }

    void resized() override
    {
        auto r = getLocalBounds();
        auto bar = r.removeFromTop(40).reduced(6);
        playButton.setBounds(bar.removeFromLeft(70));
        bar.removeFromLeft(6);
        rewindButton.setBounds(bar.removeFromLeft(70));
        bar.removeFromLeft(6);
        addTrackButton.setBounds(bar.removeFromLeft(90));
        bar.removeFromLeft(6);
        recordButton.setBounds(bar.removeFromLeft(70));
        bar.removeFromLeft(6);
        saveButton.setBounds(bar.removeFromLeft(60));
        bar.removeFromLeft(6);
        historyButton.setBounds(bar.removeFromLeft(70));
        bar.removeFromLeft(6);
        settingsButton.setBounds(bar.removeFromLeft(70));
        bar.removeFromLeft(6);
        mixerButton.setBounds(bar.removeFromLeft(60));
        status.setBounds(bar);
        if (mixer.isVisible())
            mixer.setBounds(r.removeFromBottom(MixerPanel::kPanelH));
        else if (pianoRoll.isVisible())
            pianoRoll.setBounds(r.removeFromBottom(PianoRollPanel::kPanelH));
        chainPanel.setBounds(r.removeFromRight(ChainPanel::kWidth));
        arrangement.setBounds(r);
    }

    /** The bottom dock holds one editor at a time (mixer OR piano roll). */
    void setBottomPanel(juce::Component* panel)
    {
        mixer.setVisible(panel == &mixer);
        pianoRoll.setVisible(panel == &pianoRoll);
        mixerButton.setToggleState(panel == &mixer, juce::dontSendNotification);
        resized();
    }

    void setMixerVisible(bool visible)
    {
        setBottomPanel(visible ? &mixer : nullptr);
    }

    void paint(juce::Graphics& g) override { g.fillAll(juce::Colour(0xff14171a)); }

    bool keyPressed(const juce::KeyPress& key) override
    {
        const auto cmd = juce::ModifierKeys::commandModifier;
        if (key == juce::KeyPress('z', cmd, 0)) { state.performUndo(); return true; }
        if (key == juce::KeyPress('z', cmd | juce::ModifierKeys::shiftModifier, 0))
        {
            state.performRedo();
            return true;
        }
        if (key == juce::KeyPress('s', cmd, 0)) { state.performSave(); return true; } // §7.2

        // U1: universal edit shortcuts on the selected clip (DAWdesign §5)
        const auto sel = state.selectedClip();
        if (key == juce::KeyPress('c', cmd, 0) && sel.valid())
        {
            state.copyClip(sel.trackId, sel.clipId);
            return true;
        }
        if (key == juce::KeyPress('x', cmd, 0) && sel.valid())
        {
            state.cutClip(sel.trackId, sel.clipId);
            return true;
        }
        if (key == juce::KeyPress('v', cmd, 0) && state.hasClipboard())
        {
            // paste at the playhead on the selected (or first) track
            const auto track = !state.selectedTrack().empty() ? state.selectedTrack()
                               : state.model.tracks.empty() ? std::string()
                                                            : state.model.tracks.front().id;
            if (!track.empty())
                state.pasteClip(track, state.engine.transport().position.load());
            return true;
        }
        if (key == juce::KeyPress('d', cmd, 0) && sel.valid())
        {
            state.duplicateClip(sel.trackId, sel.clipId);
            return true;
        }
        if (key == juce::KeyPress('e', cmd, 0)) { state.splitSelectedAtPlayhead(); return true; }
        if (key == juce::KeyPress('l', cmd, 0)) { arrangement.loopSelection(); return true; }
        if (key == juce::KeyPress(juce::KeyPress::returnKey)) // return to zero
        {
            state.engine.transport().seek(0);
            arrangement.repaint();
            return true;
        }
        if (key == juce::KeyPress('x', juce::ModifierKeys(), 0)) // X = mixer (Logic)
        {
            setMixerVisible(!mixer.isVisible());
            return true;
        }
        if (key == juce::KeyPress('r', juce::ModifierKeys(), 0)) // R = record-arm
        {
            if (!state.selectedTrack().empty()) state.toggleArm(state.selectedTrack());
            return true;
        }
        if (arrangement.handleKey(key)) return true; // Z, +/-, Cmd+4 snap
        if (key == juce::KeyPress(juce::KeyPress::spaceKey))
        {
            // space = play/stop; a quick double-tap also rewinds to the start
            const auto now = juce::Time::getMillisecondCounter();
            const bool doubleTap = now - lastSpacePress < 400;
            lastSpacePress = now;
            auto& t = state.engine.transport();
            if (doubleTap)
            {
                t.playing = false;
                t.seek(0);
            }
            else t.playing = !t.playing.load();
            playButton.setButtonText(t.playing.load() ? "Stop" : "Play");
            arrangement.repaint();
            return true;
        }
        return false;
    }


    void showHistory()
    {
        juce::DialogWindow::LaunchOptions opts;
        opts.content.setOwned(new HistoryPanel(state));
        opts.dialogTitle = "Version history";
        opts.dialogBackgroundColour = juce::Colour(0xff1a1e23);
        opts.resizable = true;
        opts.launchAsync();
    }

private:
    void timerCallback() override
    {
        if (juce::Time::getMillisecondCounter() > toastUntil)
        {
            toastText.clear();
            stopTimer();
            refreshStatus();
        }
    }

    void refreshStatus()
    {
        juce::String peers;
        for (const auto& [id, p] : state.session.peers())
            peers << (peers.isEmpty() ? "" : ", ") << id;
        status.setText(
            (toastText.isNotEmpty() ? "⚠ " + toastText + "   |   " : juce::String())
                + statusText + (peers.isEmpty() ? "" : "  |  peers: " + peers),
            juce::dontSendNotification);
    }

    AppState state;
    ArrangementView arrangement;
    ChainPanel chainPanel;
    MixerPanel mixer;
    PianoRollPanel pianoRoll;
    juce::TextButton playButton { "Play" }, rewindButton { "|<" }, addTrackButton { "+ Track" };
    juce::TextButton recordButton { "Rec" };
    juce::TextButton saveButton { "Save" }, historyButton { "History" },
                     settingsButton { "Settings" }, mixerButton { "Mixer" };
    juce::Label status;
    juce::String statusText;
    juce::String toastText;
    uint32_t toastUntil = 0;
    uint32_t lastSpacePress = 0;
};

class DawApplication : public juce::JUCEApplication
{
public:
    const juce::String getApplicationName() override { return "DAW P1"; }
    const juce::String getApplicationVersion() override { return "0.1.0"; }

    void initialise(const juce::String&) override
    {
        // P6 hardening: crash reports for the beta feedback loop. The op log
        // means a crash never loses edits; this tells us WHY it crashed.
        juce::SystemStats::setApplicationCrashHandler([](void*) {
            const auto log = juce::File::getSpecialLocation(juce::File::userHomeDirectory)
                .getChildFile("Library/Logs/DAW")
                .getChildFile("crash-" + juce::Time::getCurrentTime()
                                             .formatted("%Y%m%d-%H%M%S") + ".txt");
            log.getParentDirectory().createDirectory();
            log.replaceWithText("DAW crash @ " + juce::Time::getCurrentTime().toString(true, true)
                                + "\nOS: " + juce::SystemStats::getOperatingSystemName()
                                + "\n\nBacktrace:\n" + juce::SystemStats::getStackBacktrace());
        });

        // connection home lives in system-config.json (serverHost/serverPort/
        // defaultProject — point these at the always-on VM once it exists);
        // CLI args still override: daw_client [userId] [host] [port] [projectId]
        const SystemConfig bootConfig;
        const auto args = juce::JUCEApplication::getCommandLineParameterArray();
        const juce::String userId = args.size() > 0 ? args[0]
            : juce::SystemStats::getLogonName() + "-" + juce::String(juce::Random().nextInt(1000));
        const juce::String host = args.size() > 1 ? args[1] : bootConfig.serverHost();
        const int port = args.size() > 2 ? args[2].getIntValue() : bootConfig.serverPort();
        const juce::String projectId = args.size() > 3 ? args[3] : bootConfig.defaultProject();

        window = std::make_unique<MainWindow>("DAW P1 — " + userId,
                                              new MainComponent(userId, host, port, projectId));
    }

    void shutdown() override { window = nullptr; }

private:
    class MainWindow : public juce::DocumentWindow
    {
    public:
        MainWindow(const juce::String& name, juce::Component* content)
            : DocumentWindow(name, juce::Colour(0xff14171a), allButtons)
        {
            setUsingNativeTitleBar(true);
            setContentOwned(content, true);
            setResizable(true, true);
            centreWithSize(getWidth(), getHeight());
            setVisible(true);
        }
        void closeButtonPressed() override
        {
            juce::JUCEApplication::getInstance()->systemRequestedQuit();
        }
    };

    std::unique_ptr<MainWindow> window;
};

} // namespace daw::app

START_JUCE_APPLICATION(daw::app::DawApplication)
