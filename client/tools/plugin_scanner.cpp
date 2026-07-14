// Out-of-process plugin scanner (P4, PLAN.md §5.1). Loading unknown plugin
// binaries is the top crash source in every DAW — so it happens HERE, in a
// disposable process, never in the client. One invocation scans one path;
// a plugin that crashes on load takes this process down and the parent just
// records the failure and moves on.
//
// Usage: plugin_scanner <VST3|AU> <path>
// stdout: JSON array of plugin descriptions (may be several per bundle)
// exit:   0 = scanned (possibly zero results), non-zero/signal = plugin died

#include <juce_audio_processors/juce_audio_processors.h>
#include <cstdio>

int main(int argc, char** argv)
{
    if (argc < 3)
    {
        std::fprintf(stderr, "usage: plugin_scanner <VST3|AU> <path>\n");
        return 2;
    }
    juce::ScopedJuceInitialiser_GUI init; // some plugins require a message loop to load

    const juce::String formatName(argv[1]);
    const juce::String path(argv[2]);

    juce::AudioPluginFormatManager fm;
    fm.addDefaultFormats();
    juce::AudioPluginFormat* format = nullptr;
    for (auto* f : fm.getFormats())
        if (f->getName().equalsIgnoreCase(formatName)) format = f;
    if (format == nullptr)
    {
        std::fprintf(stderr, "unknown format %s\n", argv[1]);
        return 2;
    }

    juce::OwnedArray<juce::PluginDescription> found;
    format->findAllTypesForFile(found, path); // the dangerous line

    juce::Array<juce::var> out;
    for (const auto* d : found)
    {
        auto* o = new juce::DynamicObject();
        o->setProperty("name", d->name);
        o->setProperty("format", d->pluginFormatName);
        o->setProperty("vendor", d->manufacturerName);
        o->setProperty("version", d->version);
        o->setProperty("fileOrIdentifier", d->fileOrIdentifier);
        o->setProperty("uid", juce::String(d->uniqueId));
        o->setProperty("isInstrument", d->isInstrument);
        o->setProperty("numInputChannels", d->numInputChannels);
        o->setProperty("numOutputChannels", d->numOutputChannels);
        out.add(juce::var(o));
    }
    std::printf("%s\n", juce::JSON::toString(juce::var(out), true).toRawUTF8());
    return 0;
}
