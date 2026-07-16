// Shared-memory audio bridge layout, shared by the client's PluginProxy and
// the sandboxed plugin_host process (P4, PLAN.md §5.1).
//
// One region per plugin instance:
//   [ ShmHeader | float in[channels][maxBlock] | float out[channels][maxBlock] ]
//
// Handshake per block (single-producer/single-consumer):
//   client RT: write input + blockSize, clientSeq.store(n, release)
//   host:      spins on clientSeq != done; processes; hostSeq.store(n, release)
//   client RT: spin-waits hostSeq == n with a deadline; timeout = bypass
//              (input passes through) + a missed-block count the message
//              thread watches for dead-plugin detection.
//
// The client never blocks indefinitely on a plugin — a hung or killed
// sandbox costs its track the wet signal, never the callback.
#pragma once

#include <atomic>
#include <cstdint>
#include <string>

namespace daw::plugins
{

/** U5: one MIDI event in the shm lane (plain POD, cross-process). */
struct ShmMidiEvent
{
    int32_t sampleOffset = 0;
    uint8_t status = 0, data1 = 0, data2 = 0, pad = 0;
};

struct ShmHeader
{
    static constexpr uint32_t kMagic = 0x44503502; // "DP5" v2 (U5: +MIDI lane)
    static constexpr uint32_t kMaxMidiEvents = 256;

    uint32_t magic = kMagic;
    uint32_t maxBlock = 0;
    uint32_t numChannels = 0;
    double sampleRate = 0;

    std::atomic<uint32_t> clientSeq { 0 };  // client bumps after writing input
    std::atomic<uint32_t> hostSeq { 0 };    // host bumps after writing output
    std::atomic<uint32_t> blockSize { 0 };  // samples in the current block
    std::atomic<uint32_t> latencySamples { 0 }; // host reports plugin latency
    std::atomic<uint32_t> hostAlive { 0 };  // host heartbeats this

    // U5 MIDI lane: written by the client BEFORE clientSeq bumps, consumed
    // by the host within the same handshake (no separate synchronization)
    uint32_t numMidiEvents = 0;
    ShmMidiEvent midi[kMaxMidiEvents];

    // float data follows; use the helpers for channel pointers
};

/** Request-semaphore name for an shm region ("/daw-plg-…" -> "…-req").
    The client posts it after publishing a block; the host blocks on it
    instead of poll-sleeping — wakeup in ~10 µs instead of a 200 µs poll,
    which is what keeps 50 serial sandbox round-trips inside one callback. */
inline std::string shmSemName(const char* shmName) { return std::string(shmName) + "-req"; }

inline size_t shmSize(uint32_t channels, uint32_t maxBlock)
{
    return sizeof(ShmHeader) + 2u * channels * maxBlock * sizeof(float);
}
inline float* shmInput(ShmHeader* h, uint32_t channel)
{
    return reinterpret_cast<float*>(h + 1) + channel * h->maxBlock;
}
inline float* shmOutput(ShmHeader* h, uint32_t channel)
{
    return reinterpret_cast<float*>(h + 1) + (h->numChannels + channel) * h->maxBlock;
}

static_assert(std::atomic<uint32_t>::is_always_lock_free,
              "cross-process atomics must be lock-free");

} // namespace daw::plugins
