// Client-side plugin catalog: drives the out-of-process scanner over the
// standard plugin locations and persists what it finds. The client process
// never loads an unscanned plugin binary — the scanner child crashes so we
// don't (§5.1).
#pragma once

#include <juce_core/juce_core.h>

namespace daw::plugins
{

struct PluginInfo
{
    juce::String name, format, vendor, version, fileOrIdentifier;
    juce::String uid;
    bool isInstrument = false;

    static PluginInfo fromVar(const juce::var& v)
    {
        PluginInfo p;
        p.name = v.getProperty("name", "").toString();
        p.format = v.getProperty("format", "").toString();
        p.vendor = v.getProperty("vendor", "").toString();
        p.version = v.getProperty("version", "").toString();
        p.fileOrIdentifier = v.getProperty("fileOrIdentifier", "").toString();
        p.uid = v.getProperty("uid", "").toString();
        p.isInstrument = (bool) v.getProperty("isInstrument", false);
        return p;
    }
};

class PluginCatalog
{
public:
    PluginCatalog(const juce::File& scannerBinary, const juce::File& catalogFile)
        : scanner_(scannerBinary), catalogFile_(catalogFile)
    {
        loadCatalog();
    }

    const std::vector<PluginInfo>& plugins() const { return plugins_; }
    const juce::StringArray& failures() const { return failures_; }

    /** Scan one candidate bundle in a child process. A crashing plugin is
        recorded as a failure; it cannot take the client down. */
    bool scanPath(const juce::String& format, const juce::File& bundle)
    {
        juce::ChildProcess child;
        if (!child.start(juce::StringArray { scanner_.getFullPathName(),
                                             format, bundle.getFullPathName() }))
            return false;
        const juce::String output = child.readAllProcessOutput();
        if (!child.waitForProcessToFinish(20000) || child.getExitCode() != 0)
        {
            failures_.add(bundle.getFullPathName()); // crashed or hung: blacklist
            return false;
        }
        const auto arr = juce::JSON::parse(output);
        if (auto* list = arr.getArray())
            for (const auto& v : *list)
            {
                const auto info = PluginInfo::fromVar(v);
                // replace any stale entry for the same uid+format (C++17)
                plugins_.erase(std::remove_if(plugins_.begin(), plugins_.end(),
                    [&](const PluginInfo& e) {
                        return e.uid == info.uid && e.format == info.format;
                    }), plugins_.end());
                plugins_.push_back(info);
            }
        saveCatalog();
        return true;
    }

    /** Scan the standard VST3 locations (and any extra dirs). */
    void scanAll(const std::vector<juce::File>& extraDirs = {})
    {
        std::vector<juce::File> dirs = {
            juce::File("/Library/Audio/Plug-Ins/VST3"),
            juce::File("~/Library/Audio/Plug-Ins/VST3"),
        };
        dirs.insert(dirs.end(), extraDirs.begin(), extraDirs.end());
        for (const auto& dir : dirs)
            for (const auto& f : dir.findChildFiles(juce::File::findDirectories, false, "*.vst3"))
                scanPath("VST3", f);
    }

    const PluginInfo* findByName(const juce::String& name) const
    {
        for (const auto& p : plugins_)
            if (p.name == name) return &p;
        return nullptr;
    }

private:
    void loadCatalog()
    {
        const auto v = juce::JSON::parse(catalogFile_.loadFileAsString());
        if (auto* list = v.getProperty("plugins", juce::var()).getArray())
            for (const auto& e : *list) plugins_.push_back(PluginInfo::fromVar(e));
    }

    void saveCatalog()
    {
        juce::Array<juce::var> list;
        for (const auto& p : plugins_)
        {
            auto* o = new juce::DynamicObject();
            o->setProperty("name", p.name);
            o->setProperty("format", p.format);
            o->setProperty("vendor", p.vendor);
            o->setProperty("version", p.version);
            o->setProperty("fileOrIdentifier", p.fileOrIdentifier);
            o->setProperty("uid", p.uid);
            o->setProperty("isInstrument", p.isInstrument);
            list.add(juce::var(o));
        }
        auto* root = new juce::DynamicObject();
        root->setProperty("plugins", list);
        catalogFile_.getParentDirectory().createDirectory();
        catalogFile_.replaceWithText(juce::JSON::toString(juce::var(root)));
    }

    juce::File scanner_, catalogFile_;
    std::vector<PluginInfo> plugins_;
    juce::StringArray failures_;
};

} // namespace daw::plugins
