// Minimal RFC 6455 WebSocket client over juce::StreamingSocket — just enough
// to speak C2 to the sync server: binary messages, client-side masking,
// fragmentation reassembly, ping/pong, clean close. No TLS at P1 (LAN /
// localhost dev; wss termination is a deployment concern, not a protocol one).
//
// Threading: single-owner, poll-driven. Call poll() from one thread (message
// thread via juce::Timer, or a test loop); it drains whatever frames have
// arrived without blocking. Handshake note: we send a random
// Sec-WebSocket-Key but don't verify the Accept hash (JUCE ships no SHA-1);
// against our own server this checks nothing we don't already know.
#pragma once

#include <juce_core/juce_core.h>
#include <cstdint>
#include <functional>
#include <vector>

namespace daw::net
{

class WsClient
{
public:
    using Bytes = std::vector<uint8_t>;

    std::function<void(const Bytes&)> onMessage; // complete binary messages
    std::function<void()> onClose;

    bool connect(const juce::String& host, int port, const juce::String& path,
                 int timeoutMs = 3000)
    {
        if (!socket_.connect(host, port, timeoutMs))
            return false;

        juce::Random rng;
        uint8_t keyBytes[16];
        for (auto& b : keyBytes) b = (uint8_t) rng.nextInt(256);
        const auto key = juce::Base64::toBase64(keyBytes, sizeof(keyBytes));

        const juce::String req =
            "GET " + path + " HTTP/1.1\r\n"
            "Host: " + host + ":" + juce::String(port) + "\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Key: " + key + "\r\n"
            "Sec-WebSocket-Version: 13\r\n\r\n";
        if (socket_.write(req.toRawUTF8(), (int) req.getNumBytesAsUTF8()) < 0)
            return false;

        // read the HTTP response up to the blank line
        juce::String response;
        while (!response.contains("\r\n\r\n"))
        {
            if (socket_.waitUntilReady(true, timeoutMs) != 1) return false;
            char c = 0;
            if (socket_.read(&c, 1, true) != 1) return false;
            response += c;
            if (response.length() > 8192) return false;
        }
        open_ = response.startsWith("HTTP/1.1 101");
        return open_;
    }

    bool isOpen() const { return open_; }

    void sendBinary(const Bytes& payload)
    {
        if (!open_) return;
        Bytes frame;
        frame.reserve(payload.size() + 14);
        frame.push_back(0x82); // FIN | binary opcode

        const uint64_t n = payload.size();
        if (n < 126) frame.push_back((uint8_t) (0x80 | n)); // MASK bit | len
        else if (n <= 0xffff)
        {
            frame.push_back(0x80 | 126);
            frame.push_back((uint8_t) (n >> 8));
            frame.push_back((uint8_t) n);
        }
        else
        {
            frame.push_back(0x80 | 127);
            for (int i = 7; i >= 0; --i) frame.push_back((uint8_t) (n >> (8 * i)));
        }

        uint8_t mask[4];
        for (auto& b : mask) b = (uint8_t) rng_.nextInt(256);
        frame.insert(frame.end(), mask, mask + 4);
        for (size_t i = 0; i < payload.size(); ++i)
            frame.push_back((uint8_t) (payload[i] ^ mask[i & 3]));

        if (socket_.write(frame.data(), (int) frame.size()) < 0)
            doClose();
    }

    /** Drain everything currently readable; dispatch complete messages. */
    void poll()
    {
        while (open_ && socket_.waitUntilReady(true, 0) == 1)
        {
            uint8_t chunk[4096];
            const int got = socket_.read(chunk, sizeof(chunk), false);
            if (got <= 0) { doClose(); return; }
            rx_.insert(rx_.end(), chunk, chunk + got);
            while (parseOneFrame()) {}
        }
    }

    void close()
    {
        if (!open_) return;
        const uint8_t closeFrame[] = { 0x88, 0x80, 0, 0, 0, 0 }; // masked, empty
        socket_.write(closeFrame, sizeof(closeFrame));
        doClose();
    }

private:
    bool parseOneFrame()
    {
        if (rx_.size() < 2) return false;
        const uint8_t b0 = rx_[0], b1 = rx_[1];
        const bool fin = (b0 & 0x80) != 0;
        const uint8_t opcode = b0 & 0x0f;
        size_t pos = 2;
        uint64_t len = b1 & 0x7f;
        if (len == 126)
        {
            if (rx_.size() < 4) return false;
            len = ((uint64_t) rx_[2] << 8) | rx_[3];
            pos = 4;
        }
        else if (len == 127)
        {
            if (rx_.size() < 10) return false;
            len = 0;
            for (int i = 0; i < 8; ++i) len = (len << 8) | rx_[2 + i];
            pos = 10;
        }
        // server-to-client frames are unmasked (b1 MASK bit must be 0)
        if (rx_.size() < pos + len) return false;

        const uint8_t* payload = rx_.data() + pos;
        switch (opcode)
        {
            case 0x2: // binary
            case 0x0: // continuation
                assembling_.insert(assembling_.end(), payload, payload + len);
                if (fin)
                {
                    if (onMessage) onMessage(assembling_);
                    assembling_.clear();
                }
                break;
            case 0x9: // ping -> pong (masked, echo payload)
            {
                Bytes pong = { 0x8a, (uint8_t) (0x80 | (len & 0x7f)), 0, 0, 0, 0 };
                pong.insert(pong.end(), payload, payload + len);
                socket_.write(pong.data(), (int) pong.size());
                break;
            }
            case 0x8: // close
                rx_.erase(rx_.begin(), rx_.begin() + (long) (pos + len));
                doClose();
                return false;
            default: break; // ignore text/pong
        }
        rx_.erase(rx_.begin(), rx_.begin() + (long) (pos + len));
        return true;
    }

    void doClose()
    {
        if (!open_) return;
        open_ = false;
        socket_.close();
        if (onClose) onClose();
    }

    juce::StreamingSocket socket_;
    juce::Random rng_;
    Bytes rx_, assembling_;
    bool open_ = false;
};

} // namespace daw::net
