// TestGain — the repo's test-fixture VST3 (P4). Deliberately boring DSP so
// tests are exact: gain in dB, a settable reported-latency (drives PDC
// tests), an opaque "blob note" only visible through state round-trips, and
// a crash parameter that aborts the process on demand (sandbox kill tests).
//
// NOT a product plugin. Never ships.

#include <juce_audio_processors/juce_audio_processors.h>

class TestGainProcessor : public juce::AudioProcessor
{
public:
    TestGainProcessor()
        : juce::AudioProcessor(BusesProperties()
              .withInput("Input", juce::AudioChannelSet::stereo(), true)
              .withOutput("Output", juce::AudioChannelSet::stereo(), true))
    {
        addParameter(gainDb_ = new juce::AudioParameterFloat(
            { "gain", 1 }, "Gain", juce::NormalisableRange<float>(-24.0f, 24.0f), 0.0f));
        addParameter(latency_ = new juce::AudioParameterInt(
            { "latency", 1 }, "Latency", 0, 4096, 0));
        addParameter(crash_ = new juce::AudioParameterBool({ "crash", 1 }, "Crash", false));
    }

    void prepareToPlay(double, int maxBlock) override
    {
        delay_.setSize(2, 4096 + maxBlock);
        delay_.clear();
        delayWrite_ = 0;
        setLatencySamples(*latency_);
    }
    void releaseResources() override {}

    void processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        if (crash_->get())
            std::abort(); // sandbox crash-recovery tests

        const int lat = latency_->get();
        if (lat != getLatencySamples()) setLatencySamples(lat);

        const float g = juce::Decibels::decibelsToGain(gainDb_->get());
        const int n = buffer.getNumSamples();
        const int dlen = delay_.getNumSamples();

        for (int ch = 0; ch < juce::jmin(2, buffer.getNumChannels()); ++ch)
        {
            auto* d = delay_.getWritePointer(ch);
            auto* x = buffer.getWritePointer(ch);
            int w = delayWrite_;
            for (int i = 0; i < n; ++i)
            {
                d[w] = x[i];
                const int r = (w - lat + dlen) % dlen;
                x[i] = d[r] * g;
                w = (w + 1) % dlen;
            }
        }
        delayWrite_ = (delayWrite_ + n) % dlen;
    }

    // opaque state: params + a private note that only travels via the blob
    void getStateInformation(juce::MemoryBlock& dest) override
    {
        juce::MemoryOutputStream out(dest, false);
        out.writeFloat(*gainDb_);
        out.writeInt(*latency_);
        out.writeString(blobNote);
    }
    void setStateInformation(const void* data, int size) override
    {
        juce::MemoryInputStream in(data, (size_t) size, false);
        *gainDb_ = in.readFloat();
        *latency_ = in.readInt();
        blobNote = in.readString();
    }

    juce::String blobNote { "default" };

    const juce::String getName() const override { return "TestGain"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const juce::String getProgramName(int) override { return {}; }
    void changeProgramName(int, const juce::String&) override {}
    bool hasEditor() const override { return false; }
    juce::AudioProcessorEditor* createEditor() override { return nullptr; }

private:
    juce::AudioParameterFloat* gainDb_ = nullptr;
    juce::AudioParameterInt* latency_ = nullptr;
    juce::AudioParameterBool* crash_ = nullptr;
    juce::AudioBuffer<float> delay_;
    int delayWrite_ = 0;
};

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new TestGainProcessor(); }
