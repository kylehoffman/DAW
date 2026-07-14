// P1 walking-skeleton DAW client: live-collaborative arrangement over the
// sync server, local audio playback through the C1 snapshot engine.
//
// Usage: daw_client [userId] [host] [port] [projectId]
// Run two instances (different userIds) against one server to collaborate.

#include "AppState.h"
#include "ArrangementView.h"
#include <juce_gui_extra/juce_gui_extra.h>

namespace daw::app
{

class MainComponent : public juce::Component
{
public:
    MainComponent(const juce::String& userId, const juce::String& host, int port,
                  const juce::String& projectId)
        : state(userId), arrangement(state)
    {
        state.onModelChanged = [this] {
            arrangement.repaint();
            refreshStatus();
        };

        playButton.onClick = [this] {
            auto& t = state.engine.transport();
            t.playing = !t.playing.load();
            playButton.setButtonText(t.playing.load() ? "Stop" : "Play");
        };
        rewindButton.onClick = [this] { state.engine.transport().seek(0); arrangement.repaint(); };
        addTrackButton.onClick = [this] {
            state.addTrack("Track " + juce::String((int) state.model.tracks.size() + 1));
        };

        for (auto* b : { &playButton, &rewindButton, &addTrackButton }) addAndMakeVisible(b);
        addAndMakeVisible(status);
        addAndMakeVisible(arrangement);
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
        status.setBounds(bar);
        arrangement.setBounds(r);
    }

    void paint(juce::Graphics& g) override { g.fillAll(juce::Colour(0xff14171a)); }

private:
    void refreshStatus()
    {
        juce::String peers;
        for (const auto& [id, p] : state.session.peers())
            peers << (peers.isEmpty() ? "" : ", ") << id;
        status.setText(statusText + (peers.isEmpty() ? "" : "  |  peers: " + peers),
                       juce::dontSendNotification);
    }

    AppState state;
    ArrangementView arrangement;
    juce::TextButton playButton { "Play" }, rewindButton { "|<" }, addTrackButton { "+ Track" };
    juce::Label status;
    juce::String statusText;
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
