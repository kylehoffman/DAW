// Client-side handle to one sandboxed plugin process (P4, §5.1).
//
// RT contract: process() is wait-free-with-deadline — it hands the block to
// the sandbox and spin-waits for the result for at most ~60% of the block's
// wall duration. On timeout the block passes through dry and missedBlocks_
// grows; the message thread watches that (plus the child process) to flip
// state to Dead and surface the "crashed — restart" chip. No allocation, no
// locks, no syscalls on the success path.
//
// Message-thread API: launch/restart, setParam, getState/setState (blocking
// control-channel round-trips), latency query for PDC.
#pragma once

#include "PluginShm.h"
#include "../engine/Snapshot.h" // RtProcessor (the snapshot-carried handle)
#include <juce_core/juce_core.h>
#include <fcntl.h>
#include <semaphore.h>
#include <signal.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include <chrono>

extern char** environ;

namespace daw::plugins
{

/** Bidirectional child process (juce::ChildProcess is stdout-only; the
    control channel needs the child's stdin too). POSIX pipes + spawn. */
class BidiProcess
{
public:
    ~BidiProcess() { kill(); }

    bool start(const std::vector<juce::String>& argv)
    {
        int inPipe[2], outPipe[2]; // in = parent->child stdin, out = child stdout->parent
        if (pipe(inPipe) != 0 || pipe(outPipe) != 0) return false;

        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_adddup2(&actions, inPipe[0], STDIN_FILENO);
        posix_spawn_file_actions_adddup2(&actions, outPipe[1], STDOUT_FILENO);
        posix_spawn_file_actions_addclose(&actions, inPipe[1]);
        posix_spawn_file_actions_addclose(&actions, outPipe[0]);

        std::vector<std::string> storage;
        for (const auto& a : argv) storage.push_back(a.toStdString());
        std::vector<char*> cargv;
        for (auto& s : storage) cargv.push_back(s.data());
        cargv.push_back(nullptr);

        const int rc = posix_spawn(&pid_, cargv[0], &actions, nullptr,
                                   cargv.data(), environ);
        posix_spawn_file_actions_destroy(&actions);
        ::close(inPipe[0]);
        ::close(outPipe[1]);
        if (rc != 0) { ::close(inPipe[1]); ::close(outPipe[0]); pid_ = -1; return false; }
        stdinFd_ = inPipe[1];
        stdoutFd_ = outPipe[0];
        fcntl(stdoutFd_, F_SETFL, O_NONBLOCK);
        return true;
    }

    bool isRunning() const
    {
        if (pid_ <= 0) return false;
        return ::kill(pid_, 0) == 0 && waitpid(pid_, nullptr, WNOHANG) == 0;
    }

    void writeLine(const juce::String& s)
    {
        if (stdinFd_ < 0) return;
        const auto line = (s + "\n").toStdString();
        ::write(stdinFd_, line.data(), line.size());
    }

    /** Non-blocking single-byte read; returns -1 when nothing is buffered. */
    int readByte(char& c) { return stdoutFd_ >= 0 ? (int) ::read(stdoutFd_, &c, 1) : -1; }

    void kill(bool force = false)
    {
        if (pid_ > 0)
        {
            ::kill(pid_, force ? SIGKILL : SIGTERM);
            waitpid(pid_, nullptr, force ? 0 : WNOHANG);
        }
        if (stdinFd_ >= 0) ::close(stdinFd_);
        if (stdoutFd_ >= 0) ::close(stdoutFd_);
        stdinFd_ = stdoutFd_ = -1;
        pid_ = -1;
    }

    pid_t pid() const { return pid_; }

private:
    pid_t pid_ = -1;
    int stdinFd_ = -1, stdoutFd_ = -1;
};

class PluginProxy : public engine::RtProcessor
{
public:
    enum class State { NotStarted, Running, Dead };

    PluginProxy(const juce::File& hostBinary, const juce::String& format,
                const juce::String& bundlePath)
        : hostBinary_(hostBinary), format_(format), bundlePath_(bundlePath) {}

    ~PluginProxy() override { shutdown(); }

    /** Message thread. Launch the sandbox and wait for its ready event. */
    bool launch(double sampleRate, uint32_t maxBlock, uint32_t channels = 2)
    {
        shutdown();
        sampleRate_ = sampleRate;
        maxBlock_ = maxBlock;
        channels_ = channels;

        // create + map the shm region before the child opens it
        shmName_ = "/daw-plg-" + juce::String(getpid()) + "-"
                   + juce::String(++instanceCounter);
        shm_unlink(shmName_.toRawUTF8());
        const int fd = shm_open(shmName_.toRawUTF8(), O_CREAT | O_RDWR, 0600);
        if (fd < 0) return false;
        const size_t size = shmSize(channels, maxBlock);
        if (ftruncate(fd, (off_t) size) != 0) { ::close(fd); return false; }
        shm_ = (ShmHeader*) mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        ::close(fd);
        if (shm_ == MAP_FAILED) { shm_ = nullptr; return false; }
        new (shm_) ShmHeader();
        shm_->maxBlock = maxBlock;
        shm_->numChannels = channels;
        shm_->sampleRate = sampleRate;

        // request semaphore: client posts per block, host blocks on it
        const auto semName = shmSemName(shmName_.toRawUTF8());
        sem_unlink(semName.c_str());
        reqSem_ = sem_open(semName.c_str(), O_CREAT, 0600, 0);
        if (reqSem_ == SEM_FAILED) { reqSem_ = nullptr; return false; }

        if (!child_.start({ hostBinary_.getFullPathName(), format_, bundlePath_, shmName_,
                juce::String(sampleRate), juce::String((int) maxBlock) }))
            return false;

        // wait for the ready event (plugin load + warmup can take a moment)
        const auto ready = readReplyLine(15000);
        if (ready.getProperty("event", "").toString() != "ready")
        {
            state_ = State::Dead;
            return false;
        }
        latency_ = (int) ready.getProperty("latency", 0);
        paramsInfo_ = ready.getProperty("params", juce::var());
        missedBlocks_.store(0);
        state_ = State::Running;
        return true;
    }

    /** Kill + relaunch + restore state (the chip's Restart action). */
    bool restart(const juce::String& lastKnownStateB64 = {})
    {
        const bool ok = launch(sampleRate_, maxBlock_, channels_);
        if (ok && lastKnownStateB64.isNotEmpty()) setStateB64(lastKnownStateB64);
        return ok;
    }

    State state() const { return state_; }
    int latencySamples() const
    {
        return shm_ != nullptr && state_ == State::Running
            ? (int) shm_->latencySamples.load(std::memory_order_relaxed) : latency_;
    }
    const juce::var& paramsInfo() const { return paramsInfo_; }
    uint64_t missedBlocks() const { return missedBlocks_.load(std::memory_order_relaxed); }

    /** RT thread. Process in place; bypass (dry) on sandbox timeout. */
    /** U5 instruments: publish the block's MIDI into the shm lane, then run
        the normal handshake. Written BEFORE clientSeq bumps, so the host
        reads a consistent lane with no extra synchronization. */
    void processMidi(float* const* channels, int numChannels, int numSamples,
                     const engine::RtMidiEvent* events, int numEvents) override
    {
        if (state_ == State::Running && shm_ != nullptr)
        {
            const auto n = std::min((uint32_t) std::max(0, numEvents),
                                    plugins::ShmHeader::kMaxMidiEvents);
            for (uint32_t i = 0; i < n; ++i)
                shm_->midi[i] = { events[i].sampleOffset, events[i].status,
                                  events[i].data1, events[i].data2, 0 };
            shm_->numMidiEvents = n;
        }
        process(channels, numChannels, numSamples);
        if (state_ == State::Running && shm_ != nullptr)
            shm_->numMidiEvents = 0; // one-shot: plain process() sends none
    }

    void process(float* const* channels, int numChannels, int numSamples) override
    {
        if (state_ != State::Running || shm_ == nullptr) return; // bypass

        const auto n = (uint32_t) numSamples;
        for (uint32_t ch = 0; ch < channels_; ++ch)
            if (ch < (uint32_t) numChannels && channels[ch] != nullptr)
                std::memcpy(shmInput(shm_, ch), channels[ch], n * sizeof(float));
        shm_->blockSize.store(n, std::memory_order_release);
        const uint32_t seq = shm_->clientSeq.load(std::memory_order_relaxed) + 1;
        shm_->clientSeq.store(seq, std::memory_order_release);
        if (reqSem_ != nullptr) sem_post(reqSem_); // ~µs wakeup (CoreAudio-style)

        // deadline: 60% of the block's wall time (min 1 ms)
        const auto deadline = std::chrono::steady_clock::now()
            + std::chrono::microseconds(juce::jmax((int64_t) 1000,
                  (int64_t) (0.6e6 * numSamples / shm_->sampleRate)));
        while (shm_->hostSeq.load(std::memory_order_acquire) != seq)
        {
            if (std::chrono::steady_clock::now() > deadline)
            {
                missedBlocks_.fetch_add(1, std::memory_order_relaxed);
                return; // dry passthrough this block
            }
        }
        for (uint32_t ch = 0; ch < channels_; ++ch)
            if (ch < (uint32_t) numChannels && channels[ch] != nullptr)
                std::memcpy(channels[ch], shmOutput(shm_, ch), n * sizeof(float));
    }

    /** Message thread. Poll liveness; flips to Dead when the child is gone
        or the RT path is consistently missing its deadline. */
    void checkHealth()
    {
        if (state_ != State::Running) return;
        if (!child_.isRunning() || missedBlocks_.load() > 32)
            state_ = State::Dead;
    }

    // ---- control channel (message thread; short blocking round-trips) ------
    bool setParam(int index, double normalized)
    {
        return sendAndAwait("{\"cmd\":\"param\",\"index\":" + juce::String(index)
                            + ",\"value\":" + juce::String(normalized, 8) + "}").isObject();
    }
    bool setEditorVisible(bool visible)
    {
        return sendAndAwait(juce::String("{\"cmd\":\"editor\",\"visible\":")
                            + (visible ? "true" : "false") + "}").isObject();
    }

    /** Message thread. Drain pending async events (non-blocking); returns
        true if the user closed the editor window since the last poll —
        the blob-capture trigger (§5.2). */
    bool consumeEditorClosed()
    {
        pumpIncoming(0);
        const bool closed = editorClosed_;
        editorClosed_ = false;
        return closed;
    }
    juce::String getStateB64()
    {
        return sendAndAwait("{\"cmd\":\"getstate\"}").getProperty("reply", "").toString();
    }
    bool setStateB64(const juce::String& b64)
    {
        return sendAndAwait("{\"cmd\":\"setstate\",\"state\":\"" + b64 + "\"}").isObject();
    }

    void shutdown()
    {
        if (child_.isRunning())
        {
            sendLine("{\"cmd\":\"quit\"}");
            juce::Thread::sleep(100); // give it a moment to exit cleanly
            child_.kill();
        }
        if (shm_ != nullptr)
        {
            munmap(shm_, shmSize(channels_, maxBlock_));
            shm_ = nullptr;
            shm_unlink(shmName_.toRawUTF8());
        }
        if (reqSem_ != nullptr)
        {
            sem_close(reqSem_);
            sem_unlink(shmSemName(shmName_.toRawUTF8()).c_str());
            reqSem_ = nullptr;
        }
        state_ = State::NotStarted;
    }

private:
    void sendLine(const juce::String& s) { child_.writeLine(s); }

    juce::var sendAndAwait(const juce::String& s, int timeoutMs = 5000)
    {
        if (state_ != State::Running) return {};
        sendLine(s);
        return readReplyLine(timeoutMs);
    }

    /** Read one JSON REPLY line from the child's stdout. Skips non-JSON
        noise some plugins print; async event lines (editorClosed) are
        captured on the side, never returned as replies. `ready` is the one
        event launch() awaits, so events with that name pass through. */
    juce::var readReplyLine(int timeoutMs)
    {
        const auto deadline = juce::Time::getMillisecondCounter() + (uint32_t) timeoutMs;
        while (juce::Time::getMillisecondCounter() < deadline)
        {
            if (const auto v = pumpIncoming(1); v.isObject())
                return v;
            if (!child_.isRunning()) return {};
        }
        return {};
    }

    /** Drain available bytes; capture events; return the first non-event
        JSON object (a reply / the ready event), or void. `sleepMs` throttles
        the blocking wait inside readReplyLine; 0 = fully non-blocking. */
    juce::var pumpIncoming(int sleepMs)
    {
        while (true)
        {
            char c = 0;
            const int got = child_.readByte(c);
            if (got <= 0)
            {
                if (sleepMs > 0) juce::Thread::sleep(sleepMs);
                return {};
            }
            if (c != '\n')
            {
                lineBuf_ += juce::String::charToString((juce::juce_wchar) (uint8_t) c);
                continue;
            }
            const auto v = juce::JSON::parse(lineBuf_);
            lineBuf_.clear();
            if (!v.isObject()) continue; // plugin console noise
            const auto event = v.getProperty("event", "").toString();
            if (event == "editorClosed") { editorClosed_ = true; continue; }
            return v; // a reply, or the ready event
        }
    }

    static inline std::atomic<int> instanceCounter { 0 };

    juce::File hostBinary_;
    juce::String format_, bundlePath_, shmName_;
    BidiProcess child_;
    ShmHeader* shm_ = nullptr;
    sem_t* reqSem_ = nullptr;
    double sampleRate_ = 48000.0;
    uint32_t maxBlock_ = 2048, channels_ = 2;
    int latency_ = 0;
    juce::var paramsInfo_;
    juce::String lineBuf_;      // partial stdout line across polls
    bool editorClosed_ = false; // pending async event
    std::atomic<uint64_t> missedBlocks_ { 0 };
    State state_ = State::NotStarted;
};

} // namespace daw::plugins
