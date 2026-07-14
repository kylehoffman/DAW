// C2 protocol client (docs/contracts/C2-op-wire-schema.md) — the C++ mirror
// of server/src/client.ts, over WsClient + YrsDoc.
//
// Outgoing ops use state-vector bookkeeping instead of an update observer
// (yffi observers don't expose transaction origins): after local mutations
// the owner calls flushLocal(), which sends diffSince(lastSynced) and
// advances lastSynced. Remote applies advance lastSynced too, so remote ops
// never echo back. Yjs updates are idempotent, so overlap is always safe.
//
// Threading: message thread only. Drive poll() with a juce::Timer (UI) or a
// test loop.
#pragma once

#include "WsClient.h"
#include "../crdt/ProjectDoc.h"
#include <map>

namespace daw::net
{

using crdt::Bytes;

enum class Channel : uint8_t { Control = 0, Ops = 1, Presence = 2, Lock = 3 };
constexpr uint8_t kProtocolVersion = 1;

struct PeerPresence
{
    juce::String color;
    juce::var lastMessage; // cursor / selection / playhead, as sent
};

class SyncSession
{
public:
    std::function<void()> onRemoteChange;          // doc changed by a peer
    std::function<void()> onPresenceChange;        // peers_ / presence updated
    std::function<void(juce::String)> onError;

    SyncSession(crdt::ProjectDoc& project) : project_(project) {}

    bool connect(const juce::String& host, int port,
                 const juce::String& projectId, const juce::String& token)
    {
        ws_.onMessage = [this](const Bytes& frame) { handleFrame(frame); };
        ws_.onClose = [this] { connected_ = false; };
        if (!ws_.connect(host, port, "/")) return false;

        auto* hello = new juce::DynamicObject();
        hello->setProperty("type", "hello");
        hello->setProperty("projectId", projectId);
        hello->setProperty("userId", juce::String(project_.userId()));
        hello->setProperty("token", token);
        const Bytes sv = project_.doc().stateVector();
        hello->setProperty("stateVector", juce::Base64::toBase64(sv.data(), sv.size()));
        sendJson(Channel::Control, juce::var(hello));
        return true;
    }

    /** Pump the socket; returns true while the connection is alive. */
    bool poll()
    {
        ws_.poll();
        return ws_.isOpen();
    }

    bool isConnected() const { return connected_; }
    const juce::String& color() const { return color_; }
    const std::map<juce::String, PeerPresence>& peers() const { return peers_; }

    /** Send everything local not yet synced. Call after each gesture/edit. */
    void flushLocal()
    {
        if (!connected_) return;
        const Bytes diff = project_.doc().diffSince(lastSynced_);
        if (diff.size() > 2) // 2 bytes = empty v1 update
        {
            sendFrame(Channel::Ops, diff);
            lastSynced_ = project_.doc().stateVector();
        }
    }

    void sendPresence(const juce::var& msg)
    {
        if (connected_) sendJson(Channel::Presence, msg);
    }

    void disconnect() { ws_.close(); connected_ = false; }

private:
    void handleFrame(const Bytes& frame)
    {
        if (frame.size() < 2 || frame[0] != kProtocolVersion) return;
        const auto channel = (Channel) frame[1];
        const Bytes payload(frame.begin() + 2, frame.end());

        switch (channel)
        {
            case Channel::Control:
            {
                const auto msg = parseJson(payload);
                const auto type = msg.getProperty("type", "").toString();
                if (type == "welcome")
                {
                    color_ = msg.getProperty("color", "").toString();
                    if (auto* arr = msg.getProperty("peers", juce::var()).getArray())
                        for (const auto& p : *arr)
                            peers_[p.getProperty("userId", "").toString()] =
                                { p.getProperty("color", "").toString(), {} };
                    connected_ = true;
                    // push offline edits the server may be missing (client.ts flow)
                    const Bytes full = project_.doc().diffSince({});
                    if (full.size() > 2) sendFrame(Channel::Ops, full);
                    lastSynced_ = project_.doc().stateVector();
                    if (onPresenceChange) onPresenceChange();
                }
                else if (type == "error" && onError)
                    onError(msg.getProperty("code", "").toString() + ": "
                            + msg.getProperty("message", "").toString());
                break;
            }
            case Channel::Ops:
            {
                project_.doc().applyUpdate(payload);
                lastSynced_ = project_.doc().stateVector(); // server already has these
                if (onRemoteChange) onRemoteChange();
                break;
            }
            case Channel::Presence:
            {
                const auto msg = parseJson(payload);
                const auto userId = msg.getProperty("userId", "").toString();
                if (userId.isEmpty()) break;
                if ((bool) msg.getProperty("left", false)) peers_.erase(userId);
                else peers_[userId].lastMessage = msg;
                if (onPresenceChange) onPresenceChange();
                break;
            }
            default: break;
        }
    }

    void sendFrame(Channel channel, const Bytes& payload)
    {
        Bytes frame;
        frame.reserve(payload.size() + 2);
        frame.push_back(kProtocolVersion);
        frame.push_back((uint8_t) channel);
        frame.insert(frame.end(), payload.begin(), payload.end());
        ws_.sendBinary(frame);
    }

    void sendJson(Channel channel, const juce::var& v)
    {
        const auto s = juce::JSON::toString(v, true);
        const auto* p = (const uint8_t*) s.toRawUTF8();
        sendFrame(channel, Bytes(p, p + s.getNumBytesAsUTF8()));
    }

    static juce::var parseJson(const Bytes& payload)
    {
        return juce::JSON::parse(juce::String::fromUTF8(
            (const char*) payload.data(), (int) payload.size()));
    }

    crdt::ProjectDoc& project_;
    WsClient ws_;
    Bytes lastSynced_;
    bool connected_ = false;
    juce::String color_;
    std::map<juce::String, PeerPresence> peers_;
};

} // namespace daw::net
