// P1 walking-skeleton DAW client: live-collaborative arrangement over the
// sync server, local audio playback through the C1 snapshot engine.
//
// Usage: daw_client [userId] [host] [port] [projectId]
// Run two instances (different userIds) against one server to collaborate.

#include "AppState.h"
#include "ArrangementView.h"
#include "ChainPanel.h"
#include <juce_gui_extra/juce_gui_extra.h>

namespace daw::app
{

class MainComponent : public juce::Component,
                      private juce::Timer
{
public:
    MainComponent(const juce::String& userId, const juce::String& host, int port,
                  const juce::String& projectId)
        : state(userId), arrangement(state), chainPanel(state)
    {
        state.onModelChanged = [this] {
            arrangement.repaint();
            chainPanel.refresh();
            refreshStatus();
        };
        arrangement.onTrackSelected = [this](const std::string& trackId) {
            chainPanel.setSelectedTrack(trackId);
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
        addTrackButton.onClick = [this] {
            state.addTrack("Track " + juce::String((int) state.model.tracks.size() + 1));
        };
        recordButton.onClick = [this] {
            if (state.isRecording())
            {
                state.stopRecording();
                recordButton.setButtonText("Rec");
                recordButton.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff444444));
            }
            else if (!state.model.tracks.empty()
                     && state.startRecording(state.model.tracks.front().id))
            {
                recordButton.setButtonText("Stop");
                recordButton.setColour(juce::TextButton::buttonColourId, juce::Colours::darkred);
            }
        };
        monitorButton.setClickingTogglesState(true);
        monitorButton.onClick = [this] {
            state.setMonitoring(monitorButton.getToggleState()); // local-only (§4.4)
        };

        for (auto* b : { &playButton, &rewindButton, &addTrackButton,
                         &recordButton, &monitorButton })
            addAndMakeVisible(b);
        addAndMakeVisible(status);
        addAndMakeVisible(arrangement);
        addAndMakeVisible(chainPanel);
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
        monitorButton.setBounds(bar.removeFromLeft(90));
        status.setBounds(bar);
        chainPanel.setBounds(r.removeFromRight(ChainPanel::kWidth));
        arrangement.setBounds(r);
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
        return false;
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
    juce::TextButton playButton { "Play" }, rewindButton { "|<" }, addTrackButton { "+ Track" };
    juce::TextButton recordButton { "Rec" }, monitorButton { "Monitor" };
    juce::Label status;
    juce::String statusText;
    juce::String toastText;
    uint32_t toastUntil = 0;
};

class DawApplication : public juce::JUCEApplication
{
public:
    const juce::String getApplicationName() override { return "DAW P1"; }
    const juce::String getApplicationVersion() override { return "0.1.0"; }

    void initialise(const juce::String&) override
    {
        const auto args = juce::JUCEApplication::getCommandLineParameterArray();
        const juce::String userId = args.size() > 0 ? args[0]
            : juce::SystemStats::getLogonName() + "-" + juce::String(juce::Random().nextInt(1000));
        const juce::String host = args.size() > 1 ? args[1] : "127.0.0.1";
        const int port = args.size() > 2 ? args[2].getIntValue() : 8765;
        const juce::String projectId = args.size() > 3 ? args[3] : "default";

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
