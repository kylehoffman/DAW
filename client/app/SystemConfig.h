// §9 settings split, the P3 plumbing: PROJECT settings (tempo, sample rate,
// track cap …) live in the CRDT doc and sync to everyone; SYSTEM settings
// (device choice, buffer size, cache paths, monitoring default) are
// per-machine and live in a local JSON file. Nothing in this file ever
// enters the op stream.
#pragma once

#include <juce_core/juce_core.h>

namespace daw::app
{

class SystemConfig
{
public:
    SystemConfig()
        : file_(juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory)
                    .getChildFile("DAW/system-config.json"))
    {
        file_.getParentDirectory().createDirectory();
        config_ = juce::JSON::parse(file_.loadFileAsString());
        if (!config_.isObject())
            config_ = juce::var(new juce::DynamicObject());
    }

    juce::var get(const juce::String& key, const juce::var& fallback = {}) const
    {
        return config_.getProperty(juce::Identifier(key), fallback);
    }

    void set(const juce::String& key, const juce::var& value)
    {
        config_.getDynamicObject()->setProperty(juce::Identifier(key), value);
        save();
    }

    // typed convenience for the settings the app actually uses at P3
    juce::String preferredDevice() const { return get("audioDevice", "").toString(); }
    int bufferSize() const { return (int) get("bufferSize", 0); } // 0 = device default

    // sync server home (always-on VM); CLI args still override
    juce::String serverHost() const { return get("serverHost", "127.0.0.1").toString(); }
    int serverPort() const { return (int) get("serverPort", 8765); }
    juce::String defaultProject() const { return get("defaultProject", "default").toString(); }
    juce::File assetCacheDir() const
    {
        const auto v = get("assetCacheDir", "").toString();
        return v.isNotEmpty() ? juce::File(v)
                              : juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory)
                                    .getChildFile("DAW/asset-cache");
    }

private:
    void save() { file_.replaceWithText(juce::JSON::toString(config_)); }

    juce::File file_;
    juce::var config_;
};

} // namespace daw::app
