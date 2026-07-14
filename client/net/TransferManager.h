// C3 client transfer manager (docs/contracts/C3-asset-api.md v2.0.0):
// content-hash local files, upload with dedupe short-circuit + chunk resume,
// download into a hash-keyed local cache. All transfers run on a worker
// thread; completion callbacks are marshalled to the message thread.
//
// The upload flow is exactly C3's: init(hash) -> server either short-circuits
// ({complete:true} — the dedupe win) or reports which chunks it already has
// (`have` — resume after a crash) -> send only the missing chunks ->
// complete(hash), which the server verifies before accepting.
#pragma once

#include <juce_core/juce_core.h>
#include <juce_cryptography/juce_cryptography.h>
#include <functional>
#include <set>

namespace daw::net
{

class TransferManager
{
public:
    static constexpr int64_t kChunkSize = 1 << 20; // matches server CHUNK_SIZE

    struct Result
    {
        bool ok = false;
        bool deduped = false;     // upload skipped entirely (content known)
        int chunksSent = 0;
        juce::String assetRef;    // "sha256:<hex>"
        juce::String error;
    };

    TransferManager(const juce::String& baseUrl, const juce::File& cacheDir)
        : baseUrl_(baseUrl), cacheDir_(cacheDir)
    {
        cacheDir_.createDirectory();
    }

    /** "sha256:<hex>" of a file's contents (C3 address). */
    static juce::String hashFile(const juce::File& f)
    {
        juce::FileInputStream in(f);
        if (!in.openedOk()) return {};
        return "sha256:" + juce::SHA256(in).toHexString();
    }

    /** Blocking upload (call on a worker thread). `stopAfterChunks` < 0 means
        run to completion; >= 0 aborts after N chunks (tests exercise resume). */
    Result upload(const juce::File& file, int stopAfterChunks = -1)
    {
        Result r;
        r.assetRef = hashFile(file);
        if (r.assetRef.isEmpty()) { r.error = "unreadable file"; return r; }
        const int64_t size = file.getSize();

        // init: dedupe short-circuit or resume state
        juce::var init = postJson("/asset/init",
            "{\"size\":" + juce::String(size) + ",\"hash\":\"" + r.assetRef + "\"}");
        if (!init.isObject()) { r.error = "init failed"; return r; }
        if ((bool) init.getProperty("complete", false))
        {
            r.ok = true;
            r.deduped = true;
            return r;
        }

        const juce::String uploadId = init.getProperty("uploadId", "").toString();
        std::set<int> have;
        if (auto* arr = init.getProperty("have", juce::var()).getArray())
            for (const auto& v : *arr) have.insert((int) v);

        // send only missing chunks
        juce::FileInputStream in(file);
        const int totalChunks = (int) ((size + kChunkSize - 1) / kChunkSize);
        for (int i = 0; i < totalChunks; ++i)
        {
            if (have.count(i)) continue;
            if (stopAfterChunks >= 0 && r.chunksSent >= stopAfterChunks)
            {
                r.error = "aborted (test hook)";
                return r; // resumable: server keeps what it has
            }
            juce::MemoryBlock chunk;
            in.setPosition(i * kChunkSize);
            in.readIntoMemoryBlock(chunk, (ssize_t) juce::jmin(kChunkSize, size - i * kChunkSize));
            if (!putBytes("/asset/" + uploadId + "/chunk/" + juce::String(i), chunk))
            {
                r.error = "chunk " + juce::String(i) + " failed";
                return r;
            }
            ++r.chunksSent;
        }

        const juce::var done = postJson("/asset/" + uploadId + "/complete",
                                        "{\"hash\":\"" + r.assetRef + "\"}");
        r.ok = done.isObject() && done.getProperty("hash", "").toString() == r.assetRef;
        if (!r.ok) r.error = "complete rejected (hash mismatch?)";
        return r;
    }

    /** Blocking download into the local cache; verifies content hash on
        arrival (C3: integrity re-check). Returns the cached file, or a
        non-existent File on failure. Already-cached hashes skip the network. */
    juce::File download(const juce::String& assetRef)
    {
        const juce::File cached = cachePath(assetRef);
        if (cached.existsAsFile()) return cached; // local cache hit

        juce::URL url(baseUrl_ + "/asset/" + assetRef);
        auto stream = url.createInputStream(
            juce::URL::InputStreamOptions(juce::URL::ParameterHandling::inAddress)
                .withConnectionTimeoutMs(5000));
        if (stream == nullptr) return {};

        juce::MemoryBlock data;
        stream->readIntoMemoryBlock(data);
        juce::MemoryInputStream verify(data, false);
        if ("sha256:" + juce::SHA256(verify).toHexString() != assetRef)
            return {}; // corrupt transfer: never enters the cache

        juce::TemporaryFile tmp(cached);
        tmp.getFile().replaceWithData(data.getData(), data.getSize());
        tmp.overwriteTargetFileWithTemporary();
        return cached;
    }

    bool exists(const juce::String& assetRef)
    {
        int status = 0;
        juce::URL url(baseUrl_ + "/asset/" + assetRef + "/meta");
        auto stream = url.createInputStream(
            juce::URL::InputStreamOptions(juce::URL::ParameterHandling::inAddress)
                .withConnectionTimeoutMs(3000)
                .withStatusCode(&status));
        return stream != nullptr && status == 200;
    }

    juce::File cachePath(const juce::String& assetRef) const
    {
        return cacheDir_.getChildFile(assetRef.replaceCharacter(':', '_'));
    }

private:
    juce::var postJson(const juce::String& path, const juce::String& body)
    {
        juce::URL url = juce::URL(baseUrl_ + path).withPOSTData(body);
        auto stream = url.createInputStream(
            juce::URL::InputStreamOptions(juce::URL::ParameterHandling::inPostData)
                .withConnectionTimeoutMs(5000)
                .withExtraHeaders("Content-Type: application/json"));
        if (stream == nullptr) return {};
        return juce::JSON::parse(stream->readEntireStreamAsString());
    }

    bool putBytes(const juce::String& path, const juce::MemoryBlock& bytes)
    {
        int status = 0;
        juce::URL url = juce::URL(baseUrl_ + path)
            .withPOSTData(juce::MemoryBlock(bytes)); // body bytes
        auto stream = url.createInputStream(
            juce::URL::InputStreamOptions(juce::URL::ParameterHandling::inPostData)
                .withHttpRequestCmd("PUT")
                .withConnectionTimeoutMs(5000)
                .withStatusCode(&status));
        return stream != nullptr && status == 200;
    }

    juce::String baseUrl_;
    juce::File cacheDir_;
};

} // namespace daw::net
