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
    std::function<void()> onConnected;             // welcome received (first or re-)
    // §7.2 versions
    std::function<void(juce::var meta)> onSaved;                       // any collaborator saved
    std::function<void(juce::var list)> onVersions;                    // versions listing
    std::function<void(juce::String id, Bytes data)> onVersionData;    // one snapshot's doc bytes
    std::function<void(juce::String projectId)> onRestored;            // restore-as-copy done
    // lock channel (C2): server verdicts land here
    std::function<void(const std::string& objectId, const std::string& holder)> onLockDenied;
    std::function<void()> onLocksChanged;          // locks_ table updated (repaint)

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

    // ---- locks (C2 lock channel: server-authoritative lease) ----------------

    /** objectId -> holder userId, mirrored from server fan-out. */
    const std::map<std::string, std::string>& locks() const { return locks_; }

    bool isLockedByPeer(const std::string& objectId) const
    {
        const auto it = locks_.find(objectId);
        return it != locks_.end() && it->second != project_.userId();
    }

    void sendLock(const char* action, const std::string& objectId,
                  const char* objectKind = "clip")
    {
        if (!connected_) return;
        auto* msg = new juce::DynamicObject();
        msg->setProperty("action", action);
        msg->setProperty("objectId", juce::String(objectId));
        msg->setProperty("objectKind", objectKind);
        sendJson(Channel::Lock, juce::var(msg));
    }

    // ---- §7.2 version operations ---------------------------------------------
    void saveVersion(const juce::String& name)
    {
        sendControl([&](juce::DynamicObject& o) {
            o.setProperty("type", "save");
            o.setProperty("name", name);
        });
    }
    void requestVersions()
    {
        sendControl([](juce::DynamicObject& o) { o.setProperty("type", "versions"); });
    }
    void requestVersion(const juce::String& id)
    {
        sendControl([&](juce::DynamicObject& o) {
            o.setProperty("type", "version");
            o.setProperty("id", id);
        });
    }
    void restoreAsCopy(const juce::String& id, const juce::String& newProjectId = {})
    {
        sendControl([&](juce::DynamicObject& o) {
            o.setProperty("type", "restoreCopy");
            o.setProperty("id", id);
            if (newProjectId.isNotEmpty()) o.setProperty("newProjectId", newProjectId);
        });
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
                    if (onConnected) onConnected();
                    if (onPresenceChange) onPresenceChange();
                }
                else if (type == "saved")
                {
                    if (onSaved) onSaved(msg.getProperty("version", juce::var()));
                }
                else if (type == "versions")
                {
                    if (onVersions) onVersions(msg.getProperty("list", juce::var()));
                }
                else if (type == "version")
                {
                    juce::MemoryOutputStream decoded;
                    juce::Base64::convertFromBase64(decoded, msg.getProperty("data", "").toString());
                    const auto* p = (const uint8_t*) decoded.getData();
                    if (onVersionData)
                        onVersionData(msg.getProperty("id", "").toString(),
                                      Bytes(p, p + decoded.getDataSize()));
                }
                else if (type == "restored")
                {
                    if (onRestored) onRestored(msg.getProperty("projectId", "").toString());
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
            case Channel::Lock:
            {
                const auto msg = parseJson(payload);
                const auto type = msg.getProperty("type", "").toString();
                const auto objectId = msg.getProperty("objectId", "").toString().toStdString();
                if (type == "grant")
                    locks_[objectId] = msg.getProperty("holder", "").toString().toStdString();
                else if (type == "released")
                    locks_.erase(objectId);
                else if (type == "denied")
                {
                    if (onLockDenied)
                        onLockDenied(objectId, msg.getProperty("holder", "").toString().toStdString());
                    break; // denial doesn't change the table
                }
                else if (type == "state")
                {
                    locks_.clear();
                    if (auto* arr = msg.getProperty("locks", juce::var()).getArray())
                        for (const auto& l : *arr)
                            locks_[l.getProperty("objectId", "").toString().toStdString()] =
                                l.getProperty("holder", "").toString().toStdString();
                }
                if (onLocksChanged) onLocksChanged();
                break;
            }
            case Channel::Presence:
            {
                const auto msg = parseJson(payload);
                const auto userId = msg.getProperty("userId", "").toString();
                if (userId.isEmpty()) break;
                if ((bool) msg.getProperty("left", false))
                    peers_.erase(userId);
                else
                {
                    auto& peer = peers_[userId];
                    // presence self-describes the sender's color (join order
                    // no longer matters for cursor visibility)
                    const auto color = msg.getProperty("color", "").toString();
                    if (color.isNotEmpty()) peer.color = color;
                    if (!(bool) msg.getProperty("joined", false))
                        peer.lastMessage = msg; // join announce carries no cursor
                }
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

    void sendControl(const std::function<void(juce::DynamicObject&)>& fill)
    {
        if (!connected_) return;
        auto* o = new juce::DynamicObject();
        fill(*o);
        sendJson(Channel::Control, juce::var(o));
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
    std::map<std::string, std::string> locks_; // objectId -> holder userId
};

} // namespace daw::net
