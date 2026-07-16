// TestSynth — the repo's test-fixture INSTRUMENT VST3 (U5). Deliberately
// exact DSP so MIDI-path tests are numeric: each held note contributes a
// sine at its MIDI pitch with amplitude velocity/127 * 0.25, instant attack,
// instant release (no tail), phase reset at note-on. Deterministic across
// runs, so the offline bit-identical proof covers the MIDI path.
//
// NOT a product plugin. Never ships.

#include <juce_audio_processors/juce_audio_processors.h>
#include <cmath>

class TestSynthProcessor : public juce::AudioProcessor
{
public:
    TestSynthProcessor()
        : juce::AudioProcessor(BusesProperties()
              .withOutput("Output", juce::AudioChannelSet::stereo(), true))
    {
        addParameter(level_ = new juce::AudioParameterFloat(
            { "level", 1 }, "Level", juce::NormalisableRange<float>(0.0f, 1.0f), 1.0f));
        for (auto& v : voices_) v = {};
    }

    void prepareToPlay(double sampleRate, int) override { sampleRate_ = sampleRate; }
    void releaseResources() override {}

    void processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi) override
    {
        buffer.clear();
        const int n = buffer.getNumSamples();
        int from = 0;
        for (const auto meta : midi)
        {
            renderVoices(buffer, from, meta.samplePosition - from);
            from = meta.samplePosition;
            const auto msg = meta.getMessage();
            if (msg.isNoteOn())
            {
                auto& v = voices_[(size_t) (msg.getNoteNumber() % kVoices)];
                v.active = true;
                v.pitch = msg.getNoteNumber();
                v.amp = (float) msg.getVelocity() / 127.0f * 0.25f;
                v.phase = 0.0;
            }
            else if (msg.isNoteOff())
            {
                auto& v = voices_[(size_t) (msg.getNoteNumber() % kVoices)];
                if (v.pitch == msg.getNoteNumber()) v.active = false;
            }
            else if (msg.isController() && msg.getControllerNumber() == 123)
                for (auto& v : voices_) v.active = false; // all notes off
        }
        renderVoices(buffer, from, n - from);
    }

    // ---- boilerplate ---------------------------------------------------------
    const juce::String getName() const override { return "TestSynth"; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const juce::String getProgramName(int) override { return {}; }
    void changeProgramName(int, const juce::String&) override {}
    void getStateInformation(juce::MemoryBlock& b) override
    {
        juce::MemoryOutputStream(b, true).writeFloat(level_->get());
    }
    void setStateInformation(const void* data, int size) override
    {
        juce::MemoryInputStream in(data, (size_t) size, false);
        *level_ = in.readFloat();
    }
    juce::AudioProcessorEditor* createEditor() override
    {
        return new juce::GenericAudioProcessorEditor(*this);
    }
    bool hasEditor() const override { return true; }

private:
    static constexpr int kVoices = 16;
    struct Voice
    {
        bool active = false;
        int pitch = 0;
        float amp = 0.0f;
        double phase = 0.0;
    };

    void renderVoices(juce::AudioBuffer<float>& buffer, int start, int count)
    {
        if (count <= 0) return;
        const float master = level_->get();
        for (auto& v : voices_)
        {
            if (!v.active) continue;
            const double inc = 2.0 * juce::MathConstants<double>::pi
                               * 440.0 * std::pow(2.0, (v.pitch - 69) / 12.0) / sampleRate_;
            for (int i = 0; i < count; ++i)
            {
                const float s = v.amp * master * (float) std::sin(v.phase);
                buffer.addSample(0, start + i, s);
                buffer.addSample(1, start + i, s);
                v.phase += inc;
            }
        }
    }

    juce::AudioParameterFloat* level_ = nullptr;
    Voice voices_[kVoices];
    double sampleRate_ = 48000.0;
};

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new TestSynthProcessor(); }
