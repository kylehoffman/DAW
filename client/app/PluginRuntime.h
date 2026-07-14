// App-side plugin runtime (P4 UI bundle): owns one sandboxed PluginProxy per
// chain slot whose plugin is installed locally, keeps sandboxes in step with
// the CRDT model (params + state blobs, both directions), and surfaces slot
// status for the chain UI ("owned by X — not installed", "crashed", …).
//
// Threading: everything here runs on the message thread except sandbox
// launches, which happen on a detached worker (they can take seconds) and
// land back via MessageManager::callAsync -> onProxiesChanged (recompile).
#pragma once

#include "../engine/Model.h"
#include "../plugins/PluginCatalog.h"
#include "../plugins/PluginProxy.h"
#include <juce_events/juce_events.h>

namespace daw::app
{

class PluginRuntime
{
public:
    enum class SlotStatus { Running, Launching, NotInstalled, Crashed };

    PluginRuntime(plugins::PluginCatalog& catalog, juce::File hostBinary)
        : catalog_(catalog), hostBinary_(std::move(hostBinary)) {}

    std::function<void()> onProxiesChanged; // recompile hook (message thread)

    /** Match a slot's plugin name against the local catalog. Empty = not
        installed on this machine (§5.3: never run what you don't have). */
    juce::String bundlePathFor(const engine::PluginSlotModel& slot) const
    {
        for (const auto& p : catalog_.plugins())
            if (p.name == juce::String(slot.name) && p.format == "VST3")
                return p.fileOrIdentifier;
        return {};
    }

    /** Reconcile sandboxes with the model: launch newly-appeared slots
        (async), shut down removed ones, flip crashed ones to chips. */
    void syncWithModel(const engine::ProjectModel& model, double sampleRate)
    {
        std::set<std::string> wanted;
        for (const auto& t : model.tracks)
            for (const auto& s : t.chain)
            {
                wanted.insert(s.id);
                if (proxies_.count(s.id) || launching_.count(s.id)) continue;
                const auto bundle = bundlePathFor(s);
                if (bundle.isEmpty()) continue; // NotInstalled: stem substitution covers it

                launching_.insert(s.id);
                auto proxy = std::make_shared<plugins::PluginProxy>(hostBinary_, "VST3", bundle);
                std::thread([this, proxy, slotId = s.id, sampleRate] {
                    const bool ok = proxy->launch(sampleRate, 2048);
                    juce::MessageManager::callAsync([this, proxy, slotId, ok] {
                        launching_.erase(slotId);
                        if (ok) proxies_[slotId] = proxy;
                        if (onProxiesChanged) onProxiesChanged();
                    });
                }).detach();
            }

        for (auto it = proxies_.begin(); it != proxies_.end();)
        {
            if (!wanted.count(it->first))
            {
                // the RT thread may still hold a snapshot referencing this
                // proxy: republish first (caller recompiles after sync),
                // destroy a few ticks later (graveyard, pollHealthAndEditors)
                graveyard_.push_back({ it->second, 0 });
                it = proxies_.erase(it);
            }
            else ++it;
        }
    }

    /** Push CRDT param/blob values into the sandboxes (remote edits land
        here; local edits go through setParam() below which also records
        what's applied). Blob bytes come from `fetchBlob` (asset cache). */
    void applyModelState(const engine::ProjectModel& model,
                         const std::function<juce::MemoryBlock(const std::string&)>& fetchBlob)
    {
        for (const auto& t : model.tracks)
            for (const auto& s : t.chain)
            {
                const auto it = proxies_.find(s.id);
                if (it == proxies_.end() || it->second->state() != plugins::PluginProxy::State::Running)
                    continue;
                auto& applied = appliedParams_[s.id];
                for (const auto& [index, value] : s.params)
                {
                    const auto a = applied.find(index);
                    if (a == applied.end() || std::abs(a->second - value) > 1e-9)
                    {
                        it->second->setParam(index, value);
                        applied[index] = value;
                    }
                }
                if (s.blobVersion > appliedBlobVersion_[s.id] && !s.blobRef.empty() && fetchBlob)
                {
                    const auto bytes = fetchBlob(s.blobRef);
                    if (bytes.getSize() > 0)
                    {
                        it->second->setStateB64(juce::Base64::toBase64(bytes.getData(), bytes.getSize()));
                        appliedBlobVersion_[s.id] = s.blobVersion;
                    }
                }
            }
    }

    /** Local param gesture: sandbox + applied cache (caller writes the CRDT). */
    void setParam(const std::string& slotId, int index, double value)
    {
        if (auto* p = proxy(slotId)) p->setParam(index, value);
        appliedParams_[slotId][index] = value;
    }

    void noteBlobApplied(const std::string& slotId, int64_t version)
    {
        appliedBlobVersion_[slotId] = version; // local capture: don't re-apply our own blob
    }

    plugins::PluginProxy* proxy(const std::string& slotId)
    {
        const auto it = proxies_.find(slotId);
        return it != proxies_.end() ? it->second.get() : nullptr;
    }

    SlotStatus status(const engine::PluginSlotModel& slot) const
    {
        if (launching_.count(slot.id)) return SlotStatus::Launching;
        const auto it = proxies_.find(slot.id);
        if (it == proxies_.end())
            return bundlePathFor(slot).isEmpty() ? SlotStatus::NotInstalled : SlotStatus::Launching;
        return it->second->state() == plugins::PluginProxy::State::Running
            ? SlotStatus::Running : SlotStatus::Crashed;
    }

    /** Timer tick: health checks + "did the user close an editor window?" */
    std::vector<std::string> pollHealthAndEditors()
    {
        std::vector<std::string> closedEditors;
        for (auto& [id, p] : proxies_)
        {
            p->checkHealth();
            if (p->consumeEditorClosed()) closedEditors.push_back(id);
        }
        // graveyard: destroy once the RT thread has certainly moved past any
        // snapshot that referenced the proxy (a few ticks >> a few blocks)
        for (auto it = graveyard_.begin(); it != graveyard_.end();)
        {
            if (++it->ticks > 3) { it->proxy->shutdown(); it = graveyard_.erase(it); }
            else ++it;
        }
        return closedEditors;
    }

    bool restart(const std::string& slotId, const juce::String& lastBlobB64)
    {
        auto* p = proxy(slotId);
        const bool ok = p != nullptr && p->restart(lastBlobB64);
        if (ok && onProxiesChanged) onProxiesChanged();
        return ok;
    }

    void shutdownAll()
    {
        for (auto& [id, p] : proxies_) p->shutdown();
        proxies_.clear();
    }

private:
    plugins::PluginCatalog& catalog_;
    juce::File hostBinary_;
    // shared_ptr: launch worker + map both hold it; snapshots only ever see
    // the raw RtProcessor* while the proxy is alive in the map
    std::map<std::string, std::shared_ptr<plugins::PluginProxy>> proxies_;
    struct Grave { std::shared_ptr<plugins::PluginProxy> proxy; int ticks; };
    std::vector<Grave> graveyard_;
    std::set<std::string> launching_;
    std::map<std::string, std::map<int, double>> appliedParams_;
    std::map<std::string, int64_t> appliedBlobVersion_;
};

} // namespace daw::app
