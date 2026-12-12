#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_dsp/juce_dsp.h>

using APVTS = juce::AudioProcessorValueTreeState;
using Coefs = juce::dsp::IIR::ArrayCoefficients<float>;
using EQ = juce::dsp::ProcessorDuplicator<juce::dsp::IIR::Filter<float>, juce::dsp::IIR::Coefficients<float>>;

static APVTS::ParameterLayout layout()
{
    APVTS::ParameterLayout l;
    auto add = [&l](const char* id, const char* name, float lo, float hi, float def, float step) {
        l.add(std::make_unique<juce::AudioParameterFloat>(juce::ParameterID{id, 1}, name,
              juce::NormalisableRange<float>(lo, hi, step), def));
    };
    for (auto* id : {"from", "to"})
    {
        juce::NormalisableRange<float> r(220.0f, 880.0f, 0.1f);
        r.setSkewForCentre(440.0f);   // 440 tepat di tengah knob
        l.add(std::make_unique<juce::AudioParameterFloat>(juce::ParameterID{id, 1}, id, r,
              juce::String(id) == "from" ? 440.0f : 432.0f));
    }
    add("tape", "Tape", 0.0f, 100.0f, 35.0f, 1.0f);
    return l;
}

class TapeTune : public juce::AudioProcessor
{
public:
    static constexpr int N = 1 << 14, kHead = 4;

    TapeTune() : AudioProcessor(BusesProperties()
        .withInput("In", juce::AudioChannelSet::stereo())
        .withOutput("Out", juce::AudioChannelSet::stereo())),
        params(*this, nullptr, "P", layout()) {}

    void prepareToPlay(double rate, int block) override
    {
        sr = rate;
        W = (float) juce::roundToInt(0.05 * rate);   // jendela 50 ms
        setLatencySamples((int) (W * 0.5f) + kHead);
        for (auto& b : buf) b.fill(0.0f);
        wpos = 0; d1 = 0.0f; lfoA = lfoB = 0.0;
        juce::dsp::ProcessSpec spec{rate, (juce::uint32) block, 2};
        bump.prepare(spec); soft.prepare(spec); dc.prepare(spec);
        os.initProcessing((size_t) block); os.reset();
        setLatencySamples((int) (W * 0.5f) + kHead + juce::roundToInt(os.getLatencyInSamples()));
    }
    void releaseResources() override {}

    bool isBusesLayoutSupported(const BusesLayout& b) const override
    {
        auto out = b.getMainOutputChannelSet();
        return out == b.getMainInputChannelSet()
            && (out == juce::AudioChannelSet::mono() || out == juce::AudioChannelSet::stereo());
    }

    // Catmull-Rom, membaca sampel yang ditulis 'delay' sampel lalu
    float tap(const std::array<float, N>& b, float delay) const
    {
        float pos = (float) wpos - delay;
        int i = (int) std::floor(pos);
        const float f = pos - (float) i;
        auto at = [&](int k) { return b[(size_t) ((k % N + N) % N)]; };
        const float y0 = at(i - 1), y1 = at(i), y2 = at(i + 1), y3 = at(i + 2);
        return y1 + 0.5f * f * (y2 - y0 + f * (2.0f * y0 - 5.0f * y1 + 4.0f * y2 - y3
                                + f * (3.0f * (y1 - y2) + y3 - y0)));
    }

    void processBlock(juce::AudioBuffer<float>& audio, juce::MidiBuffer&) override
    {
        juce::ScopedNoDenormals noDenormals;
        const int ch = juce::jmin(2, audio.getNumChannels()), n = audio.getNumSamples();
        const float from = params.getRawParameterValue("from")->load();
        const float to   = params.getRawParameterValue("to")->load();
        const float t    = params.getRawParameterValue("tape")->load() / 100.0f;
        const float ratio = to / from;
        const double inc1 = 0.7 / sr, inc2 = 6.5 / sr;

        for (int s = 0; s < n; ++s)
        {
            // wow & flutter tipis ala tape (dalam cent)
            const float cents = t * (4.0f * std::sin((float) (juce::MathConstants<double>::twoPi * lfoA))
                                   + 1.0f * std::sin((float) (juce::MathConstants<double>::twoPi * lfoB)));
            lfoA += inc1; lfoB += inc2;
            if (lfoA >= 1.0) lfoA -= 1.0;
            if (lfoB >= 1.0) lfoB -= 1.0;
            const float r = ratio * std::exp2(cents / 1200.0f);

            d1 += 1.0f - r;
            if (d1 >= W) d1 -= W;
            if (d1 < 0.0f) d1 += W;
            float d2 = d1 + 0.5f * W;
            if (d2 >= W) d2 -= W;
            const float s1 = std::sin(juce::MathConstants<float>::pi * d1 / W);
            const float s2 = std::sin(juce::MathConstants<float>::pi * d2 / W);

            for (int c = 0; c < ch; ++c)
            {
                auto* d = audio.getWritePointer(c);
                buf[(size_t) c][(size_t) wpos] = d[s];
                d[s] = tap(buf[(size_t) c], d1 + kHead) * s1 * s1
                     + tap(buf[(size_t) c], d2 + kHead) * s2 * s2;
            }
            wpos = (wpos + 1) % N;
        }

        // Tape: saturasi asimetris 4x oversampling, head bump, high yang halus
        juce::dsp::AudioBlock<float> block(audio);
        juce::dsp::ProcessContextReplacing<float> ctx(block);
        auto db = [](float x) { return juce::Decibels::decibelsToGain(x); };
        if (t > 0.0f)
        {
            const float k = 1.0f + 2.5f * t, bias = 0.15f * t, t0 = std::tanh(bias);
            const float norm = 1.0f / (k * (1.0f - t0 * t0));
            auto up = os.processSamplesUp(block);
            for (size_t i = 0; i < up.getNumChannels(); ++i)
            {
                auto* d = up.getChannelPointer(i);
                for (size_t s = 0; s < up.getNumSamples(); ++s)
                    d[s] = (std::tanh(k * d[s] + bias) - t0) * norm;
            }
            os.processSamplesDown(block);
        }
        *bump.state = Coefs::makePeakFilter(sr, 90.0f, 0.9f, db(1.5f * t));
        *soft.state = Coefs::makeHighShelf(sr, 13000.0f, 0.707f, db(-3.0f * t));
        *dc.state   = Coefs::makeHighPass(sr, 20.0f, 0.707f);
        bump.process(ctx); soft.process(ctx); dc.process(ctx);
    }

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const juce::String getName() const override { return "TapeTune"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const juce::String getProgramName(int) override { return {}; }
    void changeProgramName(int, const juce::String&) override {}
    void getStateInformation(juce::MemoryBlock& d) override
    {
        if (auto xml = params.copyState().createXml()) copyXmlToBinary(*xml, d);
    }
    void setStateInformation(const void* d, int size) override
    {
        if (auto xml = getXmlFromBinary(d, size)) params.replaceState(juce::ValueTree::fromXml(*xml));
    }

    APVTS params;
private:
    double sr = 44100.0, lfoA = 0.0, lfoB = 0.0;
    float W = 2205.0f, d1 = 0.0f;
    int wpos = 0;
    std::array<float, N> buf[2];
    EQ bump, soft, dc;
    juce::dsp::Oversampling<float> os {2, 2, juce::dsp::Oversampling<float>::filterHalfBandPolyphaseIIR};
};

class Editor : public juce::AudioProcessorEditor, private juce::Timer
{
public:
    explicit Editor(TapeTune& p) : AudioProcessorEditor(p), proc(p)
    {
        const char* ids[]   = {"from", "to", "tape"};
        const char* names[] = {"From", "To", "Tape"};
        for (int i = 0; i < 3; ++i)
        {
            auto& k = knobs[i];
            k.setSliderStyle(juce::Slider::RotaryHorizontalVerticalDrag);
            k.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 80, 22);
            k.setTextValueSuffix(i < 2 ? " Hz" : " %");
            k.setColour(juce::Slider::rotarySliderFillColourId, juce::Colour(0xfff59e0b));
            k.setColour(juce::Slider::textBoxOutlineColourId, juce::Colours::transparentBlack);
            addAndMakeVisible(k);
            attach[i] = std::make_unique<APVTS::SliderAttachment>(p.params, ids[i], k);
            labels[i].setText(names[i], juce::dontSendNotification);
            labels[i].setJustificationType(juce::Justification::centred);
            addAndMakeVisible(labels[i]);
        }
        info.setJustificationType(juce::Justification::centred);
        info.setFont(juce::FontOptions(18.0f));
        addAndMakeVisible(info);
        setSize(480, 330);
        startTimerHz(10);
        timerCallback();
    }
    void paint(juce::Graphics& g) override
    {
        g.fillAll(juce::Colour(0xff1c1712));
        g.setColour(juce::Colours::white);
        g.setFont(24.0f);
        g.drawText("TAPE TUNE", 0, 14, getWidth(), 30, juce::Justification::centred);
    }
    void resized() override
    {
        info.setBounds(0, 52, getWidth(), 28);
        for (int i = 0; i < 3; ++i)
        {
            knobs[i].setBounds(15 + i * 155, 95, 140, 170);
            labels[i].setBounds(15 + i * 155, 270, 140, 24);
        }
    }
    void timerCallback() override
    {
        const float f = proc.params.getRawParameterValue("from")->load();
        const float t = proc.params.getRawParameterValue("to")->load();
        info.setText(juce::String(f, 1) + " Hz -> " + juce::String(t, 1) + " Hz   ("
                     + juce::String(1200.0f * std::log2(t / f), 1) + " cents / "
                     + juce::String(12.0f * std::log2(t / f), 2) + " semitone)", juce::dontSendNotification);
    }
private:
    TapeTune& proc;
    juce::Slider knobs[3];
    juce::Label labels[3], info;
    std::unique_ptr<APVTS::SliderAttachment> attach[3];
};

juce::AudioProcessorEditor* TapeTune::createEditor() { return new Editor(*this); }
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new TapeTune(); }
