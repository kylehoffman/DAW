// Sandboxed plugin host (P4, §5.1): one plugin per process. The in-process
// hosting from the P0-E spike deliberately does not ship — this process is
// the blast radius for third-party code. If the plugin crashes, we die and
// the client's track goes dry until the user restarts us (chip UX).
//
// Usage: plugin_host <VST3> <bundlePath> <shmName> <sampleRate> <maxBlock>
//
// Audio: shared-memory ring (PluginShm.h), serviced by a dedicated thread.
// Control: line-delimited JSON on stdin/stdout —
//   in : {"cmd":"param","index":i,"value":v}         normalized 0..1
//        {"cmd":"params"}                            -> params list
//        {"cmd":"getstate"} / {"cmd":"setstate","state":b64}
//        {"cmd":"quit"}
//   out: {"event":"ready","latency":n,"params":[...]} once at startup
//        {"reply":...} for each request

#include "../plugins/PluginShm.h"
#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_gui_basics/juce_gui_basics.h>
#include <fcntl.h>
#include <semaphore.h>
#include <sys/mman.h>
#include <unistd.h>
#include <thread>

using namespace daw::plugins;

static std::unique_ptr<juce::AudioPluginInstance> plugin;
static ShmHeader* shm = nullptr;
static sem_t* reqSem = SEM_FAILED;
static std::atomic<bool> running { true };

static void reply(const juce::var& v);

// ---- native plugin editor, hosted IN THIS PROCESS (P4 UI) -------------------
// The editor window lives inside the sandbox: full native GUI, and a GUI
// crash has the same blast radius as a DSP crash — this process, not the DAW.
struct EditorWindow : juce::DocumentWindow
{
    EditorWindow() : DocumentWindow({}, juce::Colours::black, closeButton) {}
    void closeButtonPressed() override
    {
        setVisible(false);
        auto* o = new juce::DynamicObject();
        o->setProperty("event", "editorClosed");
        reply(juce::var(o)); // client captures the state blob on this event
    }
};
static std::unique_ptr<EditorWindow> editorWindow;

static void setEditorVisible(bool visible)
{
    if (visible)
    {
        if (editorWindow == nullptr)
        {
            auto* editor = plugin->createEditorIfNeeded();
            if (editor == nullptr) return; // headless plugin: nothing to show
            editorWindow = std::make_unique<EditorWindow>();
            editorWindow->setName(plugin->getName());
            editorWindow->setContentNonOwned(editor, true);
            editorWindow->setUsingNativeTitleBar(true);
            editorWindow->centreWithSize(juce::jmax(200, editor->getWidth()),
                                         juce::jmax(100, editor->getHeight()));
        }
        juce::Process::setDockIconVisible(true);
        editorWindow->setVisible(true);
        editorWindow->toFront(true);
        juce::Process::makeForegroundProcess();
    }
    else if (editorWindow != nullptr)
        editorWindow->setVisible(false);
}

static void audioLoop()
{
    juce::AudioBuffer<float> buffer((int) shm->numChannels, (int) shm->maxBlock);
    juce::MidiBuffer midi;
    uint32_t done = shm->clientSeq.load(std::memory_order_acquire);

    while (running.load(std::memory_order_acquire))
    {
        sem_wait(reqSem); // ~10 µs wakeup when the client posts a block
        shm->hostAlive.fetch_add(1, std::memory_order_relaxed);
        const uint32_t want = shm->clientSeq.load(std::memory_order_acquire);
        if (want == done)
            continue; // spurious/quit wake
        const int n = (int) shm->blockSize.load(std::memory_order_acquire);
        for (uint32_t ch = 0; ch < shm->numChannels; ++ch)
            buffer.copyFrom((int) ch, 0, shmInput(shm, ch), n);

        juce::AudioBuffer<float> block(buffer.getArrayOfWritePointers(),
                                       (int) shm->numChannels, 0, n);
        // U5: MIDI lane -> MidiBuffer (written before clientSeq bumped, so
        // it's consistent under the same handshake)
        midi.clear();
        const uint32_t numEv = std::min(shm->numMidiEvents, ShmHeader::kMaxMidiEvents);
        for (uint32_t i = 0; i < numEv; ++i)
        {
            const auto& ev = shm->midi[i];
            midi.addEvent(juce::MidiMessage(ev.status, ev.data1, ev.data2),
                          juce::jlimit(0, n - 1, (int) ev.sampleOffset));
        }
        plugin->processBlock(block, midi);

        for (uint32_t ch = 0; ch < shm->numChannels; ++ch)
            juce::FloatVectorOperations::copy(shmOutput(shm, ch),
                                              block.getReadPointer((int) ch), n);
        shm->latencySamples.store((uint32_t) plugin->getLatencySamples(),
                                  std::memory_order_relaxed);
        done = want;
        shm->hostSeq.store(done, std::memory_order_release);
    }
}

static juce::var paramsVar()
{
    juce::Array<juce::var> list;
    const auto& params = plugin->getParameters();
    for (int i = 0; i < params.size(); ++i)
    {
        auto* o = new juce::DynamicObject();
        o->setProperty("index", i);
        o->setProperty("name", params[i]->getName(64));
        o->setProperty("value", params[i]->getValue());
        list.add(juce::var(o));
    }
    return juce::var(list);
}

static void reply(const juce::var& v)
{
    std::printf("%s\n", juce::JSON::toString(v, true).toRawUTF8());
    std::fflush(stdout);
}

int main(int argc, char** argv)
{
    if (argc < 6) { std::fprintf(stderr, "bad args\n"); return 2; }
    juce::ScopedJuceInitialiser_GUI init;

    const juce::String formatName(argv[1]), path(argv[2]), shmName(argv[3]);
    const double sampleRate = atof(argv[4]);
    const uint32_t maxBlock = (uint32_t) atoi(argv[5]);
    const uint32_t channels = 2;

    // map the region the client created
    const int fd = shm_open(shmName.toRawUTF8(), O_RDWR, 0600);
    if (fd < 0) { std::fprintf(stderr, "shm_open failed\n"); return 2; }
    shm = (ShmHeader*) mmap(nullptr, shmSize(channels, maxBlock),
                            PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    ::close(fd);
    if (shm == MAP_FAILED || shm->magic != ShmHeader::kMagic)
    {
        std::fprintf(stderr, "shm map/magic failed\n");
        return 2;
    }
    reqSem = sem_open(shmSemName(shmName.toRawUTF8()).c_str(), 0);
    if (reqSem == SEM_FAILED) { std::fprintf(stderr, "sem_open failed\n"); return 2; }

    // load the plugin (scanner already vetted this bundle, but a hostile
    // processBlock can still kill us — that's the point of this process)
    juce::AudioPluginFormatManager fm;
    fm.addDefaultFormats();
    juce::OwnedArray<juce::PluginDescription> types;
    for (auto* f : fm.getFormats())
        if (f->getName().equalsIgnoreCase(formatName))
            f->findAllTypesForFile(types, path);
    if (types.isEmpty()) { std::fprintf(stderr, "no plugin at %s\n", path.toRawUTF8()); return 2; }

    juce::String err;
    plugin = fm.createPluginInstance(*types[0], sampleRate, (int) maxBlock, err);
    if (plugin == nullptr) { std::fprintf(stderr, "instantiate failed: %s\n", err.toRawUTF8()); return 2; }
    plugin->prepareToPlay(sampleRate, (int) maxBlock);

    // pump a few blocks + message loop so VST3 controller/processor sync
    // (the P0-E settle lesson) before reporting ready
    {
        juce::AudioBuffer<float> warm((int) channels, (int) maxBlock);
        warm.clear();
        juce::MidiBuffer midi;
        for (int i = 0; i < 4; ++i) plugin->processBlock(warm, midi);
        juce::MessageManager::getInstance()->runDispatchLoopUntil(25);
    }

    std::thread audio(audioLoop);

    auto* readyObj = new juce::DynamicObject();
    readyObj->setProperty("event", "ready");
    readyObj->setProperty("latency", plugin->getLatencySamples());
    readyObj->setProperty("params", paramsVar());
    reply(juce::var(readyObj));

    // control loop: non-blocking stdin + a pumped message loop (VST3 latency
    // and other restartComponent notifications need message-thread service)
    fcntl(STDIN_FILENO, F_SETFL, O_NONBLOCK);
    std::string pending;
    while (running.load())
    {
        juce::MessageManager::getInstance()->runDispatchLoopUntil(10);

        char buf[4096];
        const ssize_t got = ::read(STDIN_FILENO, buf, sizeof(buf));
        if (got == 0) break; // parent closed our stdin: shut down
        if (got < 0) continue;
        pending.append(buf, (size_t) got);

        size_t nl;
        while ((nl = pending.find('\n')) != std::string::npos)
        {
        const std::string line = pending.substr(0, nl);
        pending.erase(0, nl + 1);
        const auto msg = juce::JSON::parse(juce::String::fromUTF8(line.c_str()));
        const auto cmd = msg.getProperty("cmd", "").toString();

        if (cmd == "param")
        {
            const int index = (int) msg.getProperty("index", -1);
            const auto& params = plugin->getParameters();
            if (index >= 0 && index < params.size())
                params[index]->setValueNotifyingHost((float) (double) msg.getProperty("value", 0.0));
            auto* o = new juce::DynamicObject();
            o->setProperty("reply", "ok");
            reply(juce::var(o));
        }
        else if (cmd == "params")
        {
            auto* o = new juce::DynamicObject();
            o->setProperty("reply", paramsVar());
            reply(juce::var(o));
        }
        else if (cmd == "getstate")
        {
            // settle before capture: param changes reach the processor on
            // the audio thread (P0-E); give it blocks if the client is idle
            juce::MessageManager::getInstance()->runDispatchLoopUntil(15);
            juce::MemoryBlock state;
            plugin->getStateInformation(state);
            auto* o = new juce::DynamicObject();
            o->setProperty("reply", juce::Base64::toBase64(state.getData(), state.getSize()));
            reply(juce::var(o));
        }
        else if (cmd == "setstate")
        {
            juce::MemoryOutputStream decoded;
            juce::Base64::convertFromBase64(decoded, msg.getProperty("state", "").toString());
            plugin->setStateInformation(decoded.getData(), (int) decoded.getDataSize());
            juce::MessageManager::getInstance()->runDispatchLoopUntil(15);
            auto* o = new juce::DynamicObject();
            o->setProperty("reply", "ok");
            reply(juce::var(o));
        }
        else if (cmd == "editor")
        {
            setEditorVisible((bool) msg.getProperty("visible", true));
            auto* o = new juce::DynamicObject();
            o->setProperty("reply", "ok");
            reply(juce::var(o));
        }
        else if (cmd == "quit")
        {
            running.store(false);
            break;
        }
        }
    }

    running.store(false);
    sem_post(reqSem); // wake the audio loop so it can observe the stop
    audio.join();
    sem_close(reqSem);
    if (editorWindow != nullptr)
    {
        editorWindow->clearContentComponent();
        if (auto* e = plugin->getActiveEditor()) delete e;
        editorWindow.reset();
    }
    plugin->releaseResources();
    plugin.reset();
    return 0;
}
