#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_dsp/juce_dsp.h>

using namespace juce;

namespace MonMaster
{
enum Param { Input, Bass, Air, Glue, Color, Width, Output, Bypass, ParamCount };
static constexpr const char* ids[] = { "input", "bass", "air", "glue", "color", "width", "output", "bypass" };

static AudioProcessorValueTreeState::ParameterLayout makeParameters()
{
    AudioProcessorValueTreeState::ParameterLayout p;
    p.add(std::make_unique<AudioParameterFloat>(ParameterID{ids[Input], 1}, "Input",
        NormalisableRange<float>(-12.0f, 12.0f, 0.1f), 0.0f, "dB"));
    p.add(std::make_unique<AudioParameterFloat>(ParameterID{ids[Bass], 1}, "Bass",
        NormalisableRange<float>(-6.0f, 6.0f, 0.1f), 0.0f, "dB"));
    p.add(std::make_unique<AudioParameterFloat>(ParameterID{ids[Air], 1}, "Air",
        NormalisableRange<float>(-6.0f, 6.0f, 0.1f), 0.0f, "dB"));
    p.add(std::make_unique<AudioParameterFloat>(ParameterID{ids[Glue], 1}, "Glue",
        NormalisableRange<float>(0.0f, 100.0f, 0.1f), 0.0f, "%"));
    p.add(std::make_unique<AudioParameterFloat>(ParameterID{ids[Color], 1}, "Color",
        NormalisableRange<float>(0.0f, 100.0f, 0.1f), 0.0f, "%"));
    p.add(std::make_unique<AudioParameterFloat>(ParameterID{ids[Width], 1}, "Stereo Width",
        NormalisableRange<float>(0.0f, 150.0f, 0.1f), 100.0f, "%"));
    p.add(std::make_unique<AudioParameterFloat>(ParameterID{ids[Output], 1}, "Output",
        NormalisableRange<float>(-12.0f, 12.0f, 0.1f), 0.0f, "dB"));
    p.add(std::make_unique<AudioParameterBool>(ParameterID{ids[Bypass], 1}, "Bypass", false));
    return p;
}

class Processor final : public AudioProcessor
{
public:
    AudioProcessorValueTreeState state { *this, nullptr, "MONMASTER_STATE", makeParameters() };
    std::atomic<float> inputPeak { -100.0f }, outputPeak { -100.0f };
    std::atomic<float> inputRms { -100.0f }, outputRms { -100.0f };
    std::atomic<float> correlation { 1.0f }, analysisProgress { 0.0f };
    std::atomic<bool> analysisRunning { false }, analysisComplete { false }, analysisRequested { false };
    std::atomic<float> analysisRmsDb { -100.0f }, analysisPeakDb { -100.0f };
    std::atomic<float> analysisLowRatio { 0.0f };

    Processor()
        : AudioProcessor(BusesProperties()
            .withInput("Input", AudioChannelSet::stereo(), true)
            .withOutput("Output", AudioChannelSet::stereo(), true)) {}

    const String getName() const override { return "MonMaster"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    bool isMidiEffect() const override { return false; }
    double getTailLengthSeconds() const override { return 0.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const String getProgramName(int) override { return {}; }
    void changeProgramName(int, const String&) override {}

    bool isBusesLayoutSupported(const BusesLayout& layouts) const override
    {
        const auto in = layouts.getMainInputChannelSet();
        const auto out = layouts.getMainOutputChannelSet();
        const bool monoOrStereo = in == AudioChannelSet::mono() || in == AudioChannelSet::stereo();
        return monoOrStereo && out == in;
    }

    void prepareToPlay(double sr, int) override
    {
        sampleRate = sr;
        bassStateL = bassStateR = airStateL = airStateR = 0.0f;
        compressorEnvelope = 0.0f;
        limiterGain = 1.0f;
        resetAnalysis();
        inputPeak.store(-100.0f); outputPeak.store(-100.0f);
        inputRms.store(-100.0f); outputRms.store(-100.0f);
    }

    void releaseResources() override { analysisRunning.store(false); }
    void reset() override
    {
        bassStateL = bassStateR = airStateL = airStateR = 0.0f;
        compressorEnvelope = 0.0f;
        limiterGain = 1.0f;
        analysisRunning.store(false);
        analysisProgress.store(0.0f);
    }
    void requestAnalysis() { analysisRequested.store(true); }

    void processBlock(AudioBuffer<float>& buffer, MidiBuffer&) override
    {
        ScopedNoDenormals noDenormals;
        const int channels = buffer.getNumChannels(), samples = buffer.getNumSamples();
        if (channels == 0 || samples == 0) return;
        const int inputChannels = jmin(channels, getTotalNumInputChannels());

        if (analysisRequested.exchange(false))
        {
            analysisSumSquares = analysisLowSquares = 0.0;
            analysisSamples = 0;
            analysisPeakLinear = analysisLowState = 0.0f;
            analysisProgress.store(0.0f);
            analysisComplete.store(false);
            analysisRunning.store(true);
        }

        const float inputGain = Decibels::decibelsToGain(state.getRawParameterValue(ids[Input])->load());
        const float outputGain = Decibels::decibelsToGain(state.getRawParameterValue(ids[Output])->load());
        const float bassDb = state.getRawParameterValue(ids[Bass])->load();
        const float airDb = state.getRawParameterValue(ids[Air])->load();
        const float glue = state.getRawParameterValue(ids[Glue])->load() * 0.01f;
        const float color = state.getRawParameterValue(ids[Color])->load() * 0.01f;
        const float width = state.getRawParameterValue(ids[Width])->load() * 0.01f;

        const bool bypassed = state.getRawParameterValue(ids[Bypass])->load() > 0.5f;
        double inSum = 0.0, outSum = 0.0, corrLR = 0.0, corrLL = 0.0, corrRR = 0.0;
        float inPk = 0.0f, outPk = 0.0f;
        const float lowCoefficient = 1.0f - std::exp(-MathConstants<float>::twoPi * 150.0f / (float)sampleRate);
        const float bassCoefficient = 1.0f - std::exp(-MathConstants<float>::twoPi * 110.0f / (float)sampleRate);
        const float airCoefficient = 1.0f - std::exp(-MathConstants<float>::twoPi * 10500.0f / (float)sampleRate);
        const float compressorAttack = std::exp(-1.0f / (0.010f * (float)sampleRate));
        const float compressorRelease = std::exp(-1.0f / (0.120f * (float)sampleRate));
        const float limiterRelease = std::exp(-1.0f / (0.080f * (float)sampleRate));
        const float limiterCeiling = Decibels::decibelsToGain(-1.0f);
        const float bassGain = Decibels::decibelsToGain(bassDb);
        const float airGain = Decibels::decibelsToGain(airDb);

        for (int i = 0; i < samples; ++i)
        {
            float left = inputChannels > 0 ? buffer.getSample(0, i) : 0.0f;
            float right = inputChannels > 1 ? buffer.getSample(1, i) : left;
            const float mono = 0.5f * (left + right);
            inSum += inputChannels > 1 ? 0.5 * ((double)left * left + (double)right * right) : (double)left * left;
            inPk = jmax(inPk, std::abs(left), std::abs(right));

            if (analysisRunning.load())
            {
                analysisSumSquares += inputChannels > 1 ? 0.5 * ((double)left * left + (double)right * right) : (double)left * left;
                analysisLowState += lowCoefficient * (mono - analysisLowState);
                analysisLowSquares += (double)analysisLowState * (double)analysisLowState;
                analysisPeakLinear = jmax(analysisPeakLinear, std::abs(left), std::abs(right));
                ++analysisSamples;
                const int targetSamples = jmax(1, (int)(sampleRate * 8.0));
                if (analysisSamples >= targetSamples)
                {
                    const double mean = analysisSumSquares / (double)analysisSamples;
                    analysisRmsDb.store(Decibels::gainToDecibels((float)std::sqrt(mean)));
                    analysisPeakDb.store(Decibels::gainToDecibels(jmax(analysisPeakLinear, 1.0e-9f)));
                    analysisLowRatio.store((float)(analysisLowSquares / jmax(analysisSumSquares, 1.0e-12)));
                    analysisProgress.store(1.0f);
                    analysisRunning.store(false);
                    analysisComplete.store(true);
                }
                else analysisProgress.store((float)analysisSamples / (float)targetSamples);
            }

            if (!bypassed)
            {
                left *= inputGain; right *= inputGain;
                const float dryLeft = left;
                bassStateL += bassCoefficient * (dryLeft - bassStateL);
                airStateL += airCoefficient * (dryLeft - airStateL);
                left = dryLeft + bassStateL * (bassGain - 1.0f)
                    + (dryLeft - airStateL) * (airGain - 1.0f);
                if (inputChannels > 1)
                {
                    const float dryRight = right;
                    bassStateR += bassCoefficient * (dryRight - bassStateR);
                    airStateR += airCoefficient * (dryRight - airStateR);
                    right = dryRight + bassStateR * (bassGain - 1.0f)
                        + (dryRight - airStateR) * (airGain - 1.0f);
                }
                if (glue > 0.0001f)
                {
                    const float detector = jmax(std::abs(left), std::abs(right));
                    const float coefficient = detector > compressorEnvelope ? compressorAttack : compressorRelease;
                    compressorEnvelope = detector + coefficient * (compressorEnvelope - detector);
                    const float detectorDb = Decibels::gainToDecibels(jmax(compressorEnvelope, 1.0e-8f));
                    const float overThreshold = jmax(0.0f, detectorDb + 18.0f);
                    const float ratio = 1.0f + 3.0f * glue;
                    const float reductionDb = jmin(12.0f, overThreshold * (1.0f - 1.0f / ratio));
                    const float gain = Decibels::decibelsToGain(-reductionDb);
                    left *= gain; right *= gain;
                }
                if (color > 0.0001f)
                {
                    const float wet = 0.35f * color;
                    left = left * (1.0f - wet) + (std::tanh(left * 1.5f) / 1.5f) * wet;
                    right = right * (1.0f - wet) + (std::tanh(right * 1.5f) / 1.5f) * wet;
                }
                if (inputChannels > 1)
                {
                    const float mid = 0.5f * (left + right);
                    const float side = 0.5f * (left - right) * width;
                    left = mid + side; right = mid - side;
                }
                left *= outputGain; right *= outputGain;
                const float samplePeak = jmax(std::abs(left), std::abs(right));
                const float wantedLimiterGain = samplePeak > limiterCeiling
                    ? limiterCeiling / samplePeak : 1.0f;
                limiterGain = wantedLimiterGain < limiterGain
                    ? wantedLimiterGain
                    : wantedLimiterGain + limiterRelease * (limiterGain - wantedLimiterGain);
                left *= limiterGain;
                right *= limiterGain;
            }
            outSum += inputChannels > 1 ? 0.5 * ((double)left * left + (double)right * right) : (double)left * left;
            outPk = jmax(outPk, std::abs(left), std::abs(right));
            corrLR += (double)left * right; corrLL += (double)left * left; corrRR += (double)right * right;
            if (inputChannels > 0) buffer.setSample(0, i, left);
            if (inputChannels > 1) buffer.setSample(1, i, right);
        }

        inputRms.store(Decibels::gainToDecibels((float)std::sqrt(inSum / (double)samples)));
        outputRms.store(Decibels::gainToDecibels((float)std::sqrt(outSum / (double)samples)));
        inputPeak.store(Decibels::gainToDecibels(jmax(inPk, 1.0e-9f)));
        outputPeak.store(Decibels::gainToDecibels(jmax(outPk, 1.0e-9f)));
        correlation.store((float)(corrLR / std::sqrt(jmax(corrLL * corrRR, 1.0e-24))));
    }

    void getStateInformation(MemoryBlock& dest) override
    {
        if (auto xml = state.copyState().createXml()) copyXmlToBinary(*xml, dest);
    }
    void setStateInformation(const void* data, int size) override
    {
        if (auto xml = getXmlFromBinary(data, size))
            if (xml->hasTagName(state.state.getType())) state.replaceState(ValueTree::fromXml(*xml));
    }
    AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }

private:
    float bassStateL = 0.0f, bassStateR = 0.0f, airStateL = 0.0f, airStateR = 0.0f;
    float compressorEnvelope = 0.0f, limiterGain = 1.0f;
    double sampleRate = 44100.0, analysisSumSquares = 0.0, analysisLowSquares = 0.0;
    int analysisSamples = 0;
    float analysisPeakLinear = 0.0f, analysisLowState = 0.0f;
    void resetAnalysis()
    {
        analysisSumSquares = analysisLowSquares = 0.0; analysisSamples = 0;
        analysisPeakLinear = analysisLowState = 0.0f;
        analysisRunning.store(false); analysisRequested.store(false);
        analysisProgress.store(0.0f); analysisComplete.store(false);
    }
};

class PremiumLookAndFeel final : public LookAndFeel_V4
{
public:
    void drawRotarySlider(Graphics& g, int x, int y, int width, int height,
                          float sliderPos, float startAngle, float endAngle,
                          Slider& slider) override
    {
        const float side = (float) jmin(width, height);
        const float radius = side * 0.39f;
        const float cx = (float) x + (float) width * 0.5f;
        const float cy = (float) y + (float) height * 0.46f;
        const float angle = startAngle + sliderPos * (endAngle - startAngle);

        g.setColour(Colour(0x55000000));
        g.fillEllipse(cx - radius - 1.0f, cy - radius + 3.0f,
                      (radius + 1.0f) * 2.0f, (radius + 1.0f) * 2.0f);

        g.setGradientFill(ColourGradient(Colour(0xff30283d), cx, cy - radius,
                                         Colour(0xff111019), cx, cy + radius, false));
        g.fillEllipse(cx - radius, cy - radius, radius * 2.0f, radius * 2.0f);

        g.setColour(Colour(0xff51465f));
        g.drawEllipse(cx - radius, cy - radius, radius * 2.0f, radius * 2.0f, 1.2f);

        const float arcRadius = radius + 5.0f;
        Path track;
        track.addCentredArc(cx, cy, arcRadius, arcRadius, 0.0f,
                            startAngle, endAngle, true);
        g.setColour(Colour(0xff393143));
        g.strokePath(track, PathStrokeType(3.0f, PathStrokeType::curved,
                                           PathStrokeType::rounded));

        Path valueArc;
        valueArc.addCentredArc(cx, cy, arcRadius, arcRadius, 0.0f,
                               startAngle, angle, true);
        const Colour accent = slider.findColour(Slider::rotarySliderFillColourId);
        g.setColour(accent);
        g.strokePath(valueArc, PathStrokeType(3.2f, PathStrokeType::curved,
                                              PathStrokeType::rounded));

        const float pointerLength = radius * 0.64f;
        const float pointerWidth = 2.6f;
        Path pointer;
        pointer.addRoundedRectangle(-pointerWidth * 0.5f, -radius * 0.78f,
                                    pointerWidth, pointerLength, 1.2f);
        g.setColour(Colour(0xfff4f1fa));
        g.fillPath(pointer, AffineTransform::rotation(angle).translated(cx, cy));

        g.setColour(Colour(0xff756b80));
        g.fillEllipse(cx - 3.0f, cy - 3.0f, 6.0f, 6.0f);
    }
};

class Editor final : public AudioProcessorEditor, private Timer
{
public:
    explicit Editor(Processor& p) : AudioProcessorEditor(p), processor(p)
    {
        setSize(820, 720);
        setResizable(true, true);
        setResizeLimits(720, 640, 1180, 900);

        configureLabel(brand, "MONMASTER", 19.0f, Colour(0xfff4f1fa), Font::bold);
        configureLabel(subtitle, "MASTERING CONSOLE  /  V1", 9.0f, Colour(0xffad8be3), Font::bold);
        configureLabel(session, "STEREO  •  REAL-TIME MONITORING", 9.0f, Colour(0xffa9a2b3), Font::bold);
        addAndMakeVisible(brand); addAndMakeVisible(subtitle); addAndMakeVisible(session);
        addAndMakeVisible(glue); addAndMakeVisible(color); addAndMakeVisible(bass); addAndMakeVisible(air);

        configureSlider(input, " dB", Colour(0xffad8be3), -12.0, 12.0);
        configureSlider(width, " %", Colour(0xff65d9c7), 0.0, 150.0);
        configureSlider(output, " dB", Colour(0xffef7489), -12.0, 12.0);
        configureSlider(glue, " %", Colour(0xff79a8f3), 0.0, 100.0);
        configureSlider(color, " %", Colour(0xfff29a61), 0.0, 100.0);
        configureSlider(bass, " dB", Colour(0xffb3d77a), -6.0, 6.0);
        configureSlider(air, " dB", Colour(0xffb3d77a), -6.0, 6.0);
        inputAttachment = std::make_unique<AudioProcessorValueTreeState::SliderAttachment>(processor.state, ids[Input], input);
        widthAttachment = std::make_unique<AudioProcessorValueTreeState::SliderAttachment>(processor.state, ids[Width], width);
        outputAttachment = std::make_unique<AudioProcessorValueTreeState::SliderAttachment>(processor.state, ids[Output], output);
        glueAttachment = std::make_unique<AudioProcessorValueTreeState::SliderAttachment>(processor.state, ids[Glue], glue);
        colorAttachment = std::make_unique<AudioProcessorValueTreeState::SliderAttachment>(processor.state, ids[Color], color);
        bassAttachment = std::make_unique<AudioProcessorValueTreeState::SliderAttachment>(processor.state, ids[Bass], bass);
        airAttachment = std::make_unique<AudioProcessorValueTreeState::SliderAttachment>(processor.state, ids[Air], air);

        bypass.setButtonText("BYPASS");
        bypass.setClickingTogglesState(true);
        bypass.setColour(TextButton::buttonColourId, Colour(0xff282333));
        bypass.setColour(TextButton::buttonOnColourId, Colour(0xff7651a5));
        bypass.setColour(TextButton::textColourOffId, Colour(0xfff4f1fa));
        bypass.setColour(TextButton::textColourOnId, Colour(0xffffffff));
        bypassAttachment = std::make_unique<AudioProcessorValueTreeState::ButtonAttachment>(processor.state, ids[Bypass], bypass);
        addAndMakeVisible(bypass);

        autoMaster.setButtonText("AUTO  /  À VENIR");
        autoMaster.setEnabled(false);
        autoMaster.setColour(TextButton::buttonColourId, Colour(0xff3a2634));
        autoMaster.setColour(TextButton::textColourOffId, Colour(0xffbda9b5));
        addAndMakeVisible(autoMaster);

        analyse.setButtonText("ANALYSER LE PASSAGE  ·  8 S");
        analyse.setColour(TextButton::buttonColourId, Colour(0xff3b2b50));
        analyse.setColour(TextButton::textColourOffId, Colour(0xfff4f1fa));
        analyse.onClick = [this]
        {
            processor.requestAnalysis();
            status.setText("Analyse en cours : lecture du signal d'entrée pendant 8 secondes…", dontSendNotification);
        };
        addAndMakeVisible(analyse);

        configureLabel(status, "L'analyse RMS est une estimation, pas une mesure LUFS.", 10.0f, Colour(0xffcfc7d9), Font::plain);
        addAndMakeVisible(status);
        addAndMakeVisible(progress);
        configureLabel(metrics, "INPUT  — dBFS     OUTPUT  — dBFS     CORRÉLATION  —", 10.0f, Colour(0xfff4f1fa), Font::bold);
        addAndMakeVisible(metrics);
        startTimerHz(15);
    }

    ~Editor() override { stopTimer(); }

    void paint(Graphics& g) override
    {
        const auto bg = Colour(0xff090810), panel = Colour(0xff171420), panelAlt = Colour(0xff1d1928);
        const auto edge = Colour(0xff393044), muted = Colour(0xffa9a2b3), purple = Colour(0xffad8be3);
        g.fillAll(bg);
        g.setColour(panel); g.fillRect(0, 0, getWidth(), 72);
        g.setColour(edge); g.drawLine(24.0f, 71.0f, (float)getWidth()-24.0f, 71.0f, 1.0f);

        auto card = [&](int x, int y, int w, int h)
        {
            g.setColour(panel); g.fillRoundedRectangle((float)x, (float)y, (float)w, (float)h, 12.0f);
            g.setColour(edge); g.drawRoundedRectangle((float)x, (float)y, (float)w, (float)h, 12.0f, 1.0f);
        };
        const int margin=24, gap=12, full=getWidth()-margin*2, col=(full-gap)/2;
        card(margin, 88, full, 166);
        card(margin, 266, col, 112); card(margin+col+gap, 266, col, 112);
        card(margin, 390, col, 112); card(margin+col+gap, 390, col, 112);
        card(margin, 514, col, 112); card(margin+col+gap, 514, col, 112);
        card(margin, 638, full, 62);

        auto moduleTitle = [&](const String& name, int x, int y, Colour c)
        {
            g.setColour(c); g.setFont(FontOptions(11.0f, Font::bold));
            g.drawText(name, x, y, 150, 18, Justification::centredLeft);
        };
        moduleTitle("SPECTRAL  /  ANALYSEUR", 40, 100, purple);
        g.setColour(muted); g.setFont(FontOptions(9.0f));
        g.drawText("Analyseur fréquentiel temps réel — prochaine étape", 40, 121, full-32, 16, Justification::centredLeft);
        const int graphX=40, graphY=145, graphW=full-64;
        g.setColour(Colour(0xff262131));
        for(int i=0;i<4;++i) g.drawHorizontalLine(graphY+i*13, (float)graphX, (float)(graphX+graphW));
        g.setColour(Colour(0xff44365b));
        Path guide; guide.startNewSubPath((float)graphX, (float)(graphY+45));
        guide.lineTo((float)(graphX+graphW*.18), (float)(graphY+23));
        guide.lineTo((float)(graphX+graphW*.35), (float)(graphY+19));
        guide.lineTo((float)(graphX+graphW*.53), (float)(graphY+21));
        guide.lineTo((float)(graphX+graphW*.70), (float)(graphY+15));
        guide.lineTo((float)(graphX+graphW*.86), (float)(graphY+20));
        guide.lineTo((float)(graphX+graphW), (float)(graphY+13));
        g.strokePath(guide, PathStrokeType(1.5f));

        moduleTitle("INPUT GAIN", 40, 278, purple);
        moduleTitle("COMP  /  COMPRESSION", margin+col+gap+16, 278, Colour(0xff79a8f3));
        moduleTitle("STEREO", 40, 402, Colour(0xff65d9c7));
        moduleTitle("ANALOG  /  SATURATION", margin+col+gap+16, 402, Colour(0xfff29a61));
        moduleTitle("OUTPUT", 40, 526, Colour(0xffef7489));
        moduleTitle("EQ  ·  CLIP  ·  LIMITER", margin+col+gap+16, 526, Colour(0xffb3d77a));
        g.setColour(muted); g.setFont(FontOptions(9.0f));
        g.drawText("GAIN D'ENTRÉE", 40, 355, 120, 14, Justification::centredLeft);
        g.drawText("COMPRESSION DOUCE · SEUIL -18 dBFS", margin+col+gap+16, 345, col-32, 14, Justification::centredLeft);
        g.drawText("LARGEUR MID / SIDE", 40, 479, 140, 14, Justification::centredLeft);
        g.drawText("SATURATION HARMONIQUE DOSÉE", margin+col+gap+16, 469, col-32, 14, Justification::centredLeft);
        g.drawText("GAIN DE SORTIE", 40, 603, 120, 14, Justification::centredLeft);
        g.drawText("BASS / AIR · SHELVES", margin+col+gap+16, 593, col-32, 14, Justification::centredLeft);

        const float in = Decibels::decibelsToGain(processor.inputPeak.load());
        const float out = Decibels::decibelsToGain(processor.outputPeak.load());
        auto meter = [&](int x, float level, const String& name, Colour c)
        {
            const int trackY=650, trackH=8, trackW=150;
            g.setColour(Colour(0xff302a3a)); g.fillRoundedRectangle((float)x,(float)trackY,(float)trackW,(float)trackH,4.0f);
            g.setColour(c); g.fillRoundedRectangle((float)x,(float)trackY,(float)(trackW*jlimit(0.0f,1.0f,level)),(float)trackH,4.0f);
            g.setColour(muted); g.setFont(FontOptions(8.0f)); g.drawText(name,x,663,trackW,12,Justification::centredLeft);
        };
        meter(40, in, "INPUT PEAK", purple); meter(220, out, "OUTPUT PEAK", Colour(0xff65d9c7));
        g.setColour(muted); g.setFont(FontOptions(8.0f));
        g.drawText("LUFS INTÉGRÉS : NON DISPONIBLES", 420, 652, full-400, 14, Justification::centredLeft);
    }

    void resized() override
    {
        const int w=getWidth(), margin=24, gap=12, full=w-margin*2, col=(full-gap)/2;
        brand.setBounds(24, 10, 190, 28); subtitle.setBounds(26, 39, 180, 16);
        session.setBounds(230, 22, 280, 20);
        bypass.setBounds(w-244, 18, 92, 34); autoMaster.setBounds(w-140, 18, 116, 34);
        input.setBounds(40, 302, 110, 54);
        width.setBounds(40, 426, 110, 54);
        output.setBounds(40, 550, 110, 54);
        glue.setBounds(w-280, 300, 110, 64);
        color.setBounds(w-280, 424, 110, 64);
        bass.setBounds(w-360, 548, 100, 64);
        air.setBounds(w-230, 548, 100, 64);
        analyse.setBounds(40, 190, 220, 30);
        status.setBounds(276, 190, full-300, 30);
        progress.setBounds(276, 224, full-300, 12);
        metrics.setBounds(40, 674, full-80, 18);
    }

private:
    Processor& processor;
    PremiumLookAndFeel premiumLookAndFeel;
    Label brand, subtitle, session, status, metrics;
    Slider input, width, output, glue, color, bass, air;
    TextButton bypass, autoMaster, analyse;
    ProgressBar progress { progressValue };
    double progressValue = 0.0;
    std::unique_ptr<AudioProcessorValueTreeState::SliderAttachment> inputAttachment, widthAttachment, outputAttachment;
    std::unique_ptr<AudioProcessorValueTreeState::SliderAttachment> glueAttachment, colorAttachment, bassAttachment, airAttachment;
    std::unique_ptr<AudioProcessorValueTreeState::ButtonAttachment> bypassAttachment;

    static void configureLabel(Label& l, const String& text, float size, Colour colour, int style)
    {
        l.setText(text, dontSendNotification);
        l.setFont(FontOptions(size, style));
        l.setColour(Label::textColourId, colour);
    }
    void configureSlider(Slider& s, const String& suffix, Colour accent, double lo, double hi)
    {
        s.setLookAndFeel(&premiumLookAndFeel);
        s.setSliderStyle(Slider::RotaryHorizontalVerticalDrag);
        s.setTextBoxStyle(Slider::TextBoxBelow, false, 66, 18);
        s.setRange(lo, hi, 0.1); s.setTextValueSuffix(suffix);
        s.setColour(Slider::rotarySliderFillColourId, accent);
        s.setColour(Slider::rotarySliderOutlineColourId, Colour(0xff49415d));
        s.setColour(Slider::thumbColourId, Colour(0xfff4f1fa));
        s.setColour(Slider::textBoxTextColourId, Colour(0xfff4f1fa));
        s.setColour(Slider::textBoxBackgroundColourId, Colour(0xff17141f));
        s.setColour(Slider::textBoxOutlineColourId, Colour(0xff49415d));
    }
    void timerCallback() override
    {
        progressValue=processor.analysisProgress.load();
        const float inRms=processor.inputRms.load(), inPeak=processor.inputPeak.load();
        const float outRms=processor.outputRms.load(), outPeak=processor.outputPeak.load();
        const float corr=processor.correlation.load();
        metrics.setText("IN  RMS "+String(inRms,1)+" dBFS  /  PEAK "+String(inPeak,1)
            +"     OUT  RMS "+String(outRms,1)+" dBFS  /  PEAK "+String(outPeak,1)
            +"     CORR  "+String(corr,2),dontSendNotification);
        if(processor.analysisComplete.exchange(false))
            status.setText("Analyse terminée — RMS "+String(processor.analysisRmsDb.load(),1)
                +" dBFS ; crête échantillon "+String(processor.analysisPeakDb.load(),1)
                +" dBFS. Ce n'est pas une mesure LUFS ni true-peak.",dontSendNotification);
        repaint();
    }
};

AudioProcessorEditor* Processor::createEditor() { return new Editor(*this); }
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new MonMaster::Processor();
}
