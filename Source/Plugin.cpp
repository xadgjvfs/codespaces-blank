#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_dsp/juce_dsp.h>

using namespace juce;
using APVTS = AudioProcessorValueTreeState;

static const Colour green (0xff39ff14), panel (0xff1b1f1c);

static APVTS::ParameterLayout makeLayout()
{
    APVTS::ParameterLayout l;
    auto add = [&l] (const char* id, const char* name, NormalisableRange<float> r, float def)
    {
        l.add (std::make_unique<AudioParameterFloat> (ParameterID { id, 1 }, name, r, def));
    };
    add ("drive",  "Drive",      { 0.0f, 48.0f, 0.1f }, 12.0f);
    add ("bits",   "Bits",       { 2.0f, 24.0f, 1.0f }, 24.0f);
    add ("down",   "Downsample", { 1.0f, 40.0f, 1.0f }, 1.0f);
    add ("tone",   "Tone",       { 200.0f, 20000.0f, 1.0f, 0.3f }, 20000.0f);
    add ("mix",    "Mix",        { 0.0f, 1.0f, 0.01f }, 1.0f);
    add ("output", "Output",     { -24.0f, 12.0f, 0.1f }, -6.0f);
    l.add (std::make_unique<AudioParameterChoice> (ParameterID { "mode", 1 }, "Mode",
           StringArray { "Soft Clip", "Hard Clip", "Foldback", "Fuzz" }, 0));
    return l;
}

class Processor : public AudioProcessor
{
public:
    APVTS state { *this, nullptr, "STATE", makeLayout() };

    Processor() : AudioProcessor (BusesProperties()
                      .withInput  ("Input",  AudioChannelSet::stereo(), true)
                      .withOutput ("Output", AudioChannelSet::stereo(), true)) {}

    void prepareToPlay (double sampleRate, int blockSize) override
    {
        dsp::ProcessSpec spec { sampleRate, (uint32) blockSize, (uint32) getTotalNumOutputChannels() };
        oversampler = std::make_unique<dsp::Oversampling<float>> (spec.numChannels, 2,
                          dsp::Oversampling<float>::filterHalfBandPolyphaseIIR, true, true);
        oversampler->initProcessing ((size_t) blockSize);
        const auto latency = oversampler->getLatencyInSamples();
        setLatencySamples (roundToInt (latency));

        mixer.prepare (spec);
        mixer.setWetLatency (latency);
        filter.prepare (spec);
        filter.reset();
        gain.prepare (spec);
        gain.setRampDurationSeconds (0.02);
        drive.reset (sampleRate * 4.0, 0.02);
        drive.setCurrentAndTargetValue (Decibels::decibelsToGain (value ("drive")));
        counter = 0;
        held[0] = held[1] = 0.0f;
    }

    void releaseResources() override {}

    bool isBusesLayoutSupported (const BusesLayout& b) const override
    {
        const auto out = b.getMainOutputChannelSet();
        return out == b.getMainInputChannelSet()
            && (out == AudioChannelSet::mono() || out == AudioChannelSet::stereo());
    }

    static float shape (float x, int mode)
    {
        switch (mode)
        {
            case 1:  return jlimit (-1.0f, 1.0f, x);
            case 2:  return std::sin (x);
            case 3:  return x >= 0.0f ? 1.0f - std::exp (-x) : -0.6f * (1.0f - std::exp (3.0f * x));
            default: return std::tanh (x);
        }
    }

    void processBlock (AudioBuffer<float>& buffer, MidiBuffer&) override
    {
        ScopedNoDenormals noDenormals;
        dsp::AudioBlock<float> block (buffer);

        mixer.setWetMixProportion (value ("mix"));
        mixer.pushDrySamples (block);

        const int mode = roundToInt (value ("mode"));
        drive.setTargetValue (Decibels::decibelsToGain (value ("drive")));

        auto up = oversampler->processSamplesUp (block);
        for (size_t i = 0; i < up.getNumSamples(); ++i)
        {
            const float d = drive.getNextValue();
            for (size_t ch = 0; ch < up.getNumChannels(); ++ch)
                up.setSample ((int) ch, (int) i, shape (d * up.getSample ((int) ch, (int) i), mode));
        }
        oversampler->processSamplesDown (block);

        // bit crusher and sample rate reducer
        const float bits = value ("bits");
        const float steps = std::pow (2.0f, bits - 1.0f);
        const int factor = roundToInt (value ("down"));
        for (int i = 0; i < buffer.getNumSamples(); ++i)
        {
            const bool grab = counter == 0;
            for (int ch = 0; ch < buffer.getNumChannels(); ++ch)
            {
                if (grab)
                {
                    const float x = buffer.getSample (ch, i);
                    held[ch] = bits < 24.0f ? std::round (x * steps) / steps : x;
                }
                buffer.setSample (ch, i, held[ch]);
            }
            counter = (counter + 1) % factor;
        }

        filter.setCutoffFrequency (jmin (value ("tone"), (float) getSampleRate() * 0.45f));
        gain.setGainDecibels (value ("output"));
        dsp::ProcessContextReplacing<float> context (block);
        filter.process (context);
        mixer.mixWetSamples (block);
        gain.process (context);
    }

    AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const String getName() const override { return "Isotope Burn"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const String getProgramName (int) override { return {}; }
    void changeProgramName (int, const String&) override {}

    void getStateInformation (MemoryBlock& data) override
    {
        if (auto xml = state.copyState().createXml())
            copyXmlToBinary (*xml, data);
    }

    void setStateInformation (const void* data, int size) override
    {
        if (auto xml = getXmlFromBinary (data, size))
            state.replaceState (ValueTree::fromXml (*xml));
    }

private:
    float value (const char* id) const { return state.getRawParameterValue (id)->load(); }

    std::unique_ptr<dsp::Oversampling<float>> oversampler;
    dsp::DryWetMixer<float> mixer { 512 };
    dsp::StateVariableTPTFilter<float> filter;
    dsp::Gain<float> gain;
    SmoothedValue<float> drive;
    float held[2] {};
    int counter = 0;
};

class Editor : public AudioProcessorEditor
{
public:
    explicit Editor (Processor& p) : AudioProcessorEditor (p)
    {
        const char* ids[]   = { "drive", "bits", "down", "tone", "mix", "output" };
        const char* names[] = { "DRIVE", "BITS", "DOWNSAMPLE", "TONE", "MIX", "OUTPUT" };
        for (int i = 0; i < 6; ++i)
        {
            auto& k = knobs[i];
            k.setSliderStyle (Slider::RotaryHorizontalVerticalDrag);
            k.setTextBoxStyle (Slider::TextBoxBelow, false, 70, 20);
            k.setColour (Slider::rotarySliderFillColourId, green);
            k.setColour (Slider::rotarySliderOutlineColourId, Colour (0xff063b00));
            k.setColour (Slider::thumbColourId, Colours::white);
            k.setColour (Slider::textBoxTextColourId, green);
            k.setColour (Slider::textBoxOutlineColourId, Colours::transparentBlack);
            addAndMakeVisible (k);
            attachments[i] = std::make_unique<APVTS::SliderAttachment> (p.state, ids[i], k);

            labels[i].setText (names[i], dontSendNotification);
            labels[i].setJustificationType (Justification::centred);
            labels[i].setColour (Label::textColourId, green);
            addAndMakeVisible (labels[i]);
        }
        mode.addItemList ({ "Soft Clip", "Hard Clip", "Foldback", "Fuzz" }, 1);
        mode.setColour (ComboBox::backgroundColourId, Colours::black);
        mode.setColour (ComboBox::textColourId, green);
        mode.setColour (ComboBox::outlineColourId, green);
        addAndMakeVisible (mode);
        modeAttachment = std::make_unique<APVTS::ComboBoxAttachment> (p.state, "mode", mode);
        setSize (780, 280);
    }

    void paint (Graphics& g) override
    {
        g.fillAll (panel);
        g.setColour (green.withAlpha (0.25f));
        g.drawRect (getLocalBounds(), 6);
        g.setColour (green);
        g.setFont (FontOptions (30.0f, Font::bold));
        g.drawText ("ISOTOPE BURN", 24, 16, 300, 36, Justification::centredLeft);
    }

    void resized() override
    {
        mode.setBounds (getWidth() - 204, 20, 180, 30);
        int x = 24;
        for (int i = 0; i < 6; ++i)
        {
            const int w = i == 0 ? 232 : 100;   // big Drive knob
            const int top = i == 0 ? 70 : 110;
            labels[i].setBounds (x, top, w, 20);
            knobs[i].setBounds (x, top + 22, w, i == 0 ? 170 : 110);
            x += w;
        }
    }

private:
    Slider knobs[6];
    Label labels[6];
    ComboBox mode;
    std::unique_ptr<APVTS::SliderAttachment> attachments[6];
    std::unique_ptr<APVTS::ComboBoxAttachment> modeAttachment;
};

AudioProcessorEditor* Processor::createEditor() { return new Editor (*this); }
AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Processor(); }
