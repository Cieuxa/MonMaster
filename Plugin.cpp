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
    std::atomic<float> analysisCrestDb { 0.0f };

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
        resetAnalysis();
        inputPeak.store(-100.0f); outputPeak.store(-100.0f);
        inputRms.store(-100.0f); outputRms.store(-100.0f);
    }

    void releaseResources() override { analysisRunning.store(false); }
    void reset() override
    {
        analysisRunning.store(false);
        analysisProgress.store(0.0f);
    }
    void requestAnalysis()
    {
        analysisRequested.store(true);
        analysisRunning.store(false);
        analysisComplete.store(false);
        analysisProgress.store(0.0f);
    }

    void cancelAnalysis()
    {
        analysisRequested.store(false);
        analysisRunning.store(false);
    }

    void processBlock(AudioBuffer<float>& buffer, MidiBuffer&) override
    {
        ScopedNoDenormals noDenormals;
        const int channels = buffer.getNumChannels(), samples = buffer.getNumSamples();
        if (channels == 0 || samples == 0) return;
        const int inputChannels = jmin(channels, getTotalNumInputChannels());

        if (analysisRequested.exchange(false))
        {
            analysisSumSquares = 0.0;
            analysisSamples = 0;
            analysisPeakLinear = 0.0f;
            analysisProgress.store(0.0f);
            analysisComplete.store(false);
            analysisRunning.store(true);
        }

        const float inputGain = Decibels::decibelsToGain(state.getRawParameterValue(ids[Input])->load());
        const float outputGain = Decibels::decibelsToGain(state.getRawParameterValue(ids[Output])->load());
        const float width = state.getRawParameterValue(ids[Width])->load() * 0.01f;
        const int analysisTargetSamples = jmax(1, (int)(sampleRate * 8.0));

        const bool bypassed = state.getRawParameterValue(ids[Bypass])->load() > 0.5f;
        double inSum = 0.0, outSum = 0.0, corrLR = 0.0, corrLL = 0.0, corrRR = 0.0;
        float inPk = 0.0f, outPk = 0.0f;

        for (int i = 0; i < samples; ++i)
        {
            float left = inputChannels > 0 ? buffer.getSample(0, i) : 0.0f;
            float right = inputChannels > 1 ? buffer.getSample(1, i) : left;
            inSum += inputChannels > 1 ? 0.5 * ((double)left * left + (double)right * right) : (double)left * left;
            inPk = jmax(inPk, std::abs(left), std::abs(right));

            if (analysisRunning.load())
            {
                analysisSumSquares += inputChannels > 1 ? 0.5 * ((double)left * left + (double)right * right) : (double)left * left;
                analysisPeakLinear = jmax(analysisPeakLinear, std::abs(left), std::abs(right));
                ++analysisSamples;
                if (analysisSamples >= analysisTargetSamples)
                {
                    const double mean = analysisSumSquares / (double)analysisSamples;
                    const float measuredPeakDb = Decibels::gainToDecibels(jmax(analysisPeakLinear, 1.0e-9f));
                    const float measuredRmsDb = Decibels::gainToDecibels((float)std::sqrt(mean));
                    analysisPeakDb.store(measuredPeakDb);
                    analysisRmsDb.store(measuredRmsDb);
                    analysisCrestDb.store(measuredPeakDb - measuredRmsDb);
                    analysisProgress.store(1.0f);
                    analysisRunning.store(false);
                    analysisComplete.store(true);
                }
            }

            if (!bypassed)
            {
                left *= inputGain;
                right *= inputGain;
                if (inputChannels > 1)
                {
                    const float mid = 0.5f * (left + right);
                    const float side = 0.5f * (left - right) * width;
                    left = mid + side;
                    right = mid - side;
                }
                left *= outputGain;
                right *= outputGain;
            }
            outSum += inputChannels > 1 ? 0.5 * ((double)left * left + (double)right * right) : (double)left * left;
            outPk = jmax(outPk, std::abs(left), std::abs(right));
            corrLR += (double)left * right; corrLL += (double)left * left; corrRR += (double)right * right;
            if (inputChannels > 0) buffer.setSample(0, i, left);
            if (inputChannels > 1) buffer.setSample(1, i, right);
        }

        if (analysisRunning.load())
            analysisProgress.store(jlimit(0.0f, 1.0f,
                (float)analysisSamples / (float)analysisTargetSamples));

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
    double sampleRate = 44100.0, analysisSumSquares = 0.0;
    int analysisSamples = 0;
    float analysisPeakLinear = 0.0f;
    void resetAnalysis()
    {
        analysisSumSquares = 0.0; analysisSamples = 0;
        analysisPeakLinear = 0.0f;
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
        setSize(920, 760);
        setResizable(true, true);
        setResizeLimits(820, 740, 1280, 980);

        configureLabel(brand, "MONMASTER", 19.0f, Colour(0xfff4f1fa), Font::bold);
        configureLabel(subtitle, "MASTERING CONSOLE  /  V1", 9.0f, Colour(0xffad8be3), Font::bold);
        configureLabel(session, "STEREO  •  REAL-TIME MONITORING", 9.0f, Colour(0xffa9a2b3), Font::bold);
        addAndMakeVisible(brand); addAndMakeVisible(subtitle); addAndMakeVisible(session);
        addAndMakeVisible(input); addAndMakeVisible(width); addAndMakeVisible(output);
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

        autoMaster.setButtonText("AUTO  ·  INACTIF");
        autoMaster.setEnabled(false);
        autoMaster.setColour(TextButton::buttonColourId, Colour(0xff3a2634));
        autoMaster.setColour(TextButton::textColourOffId, Colour(0xffbda9b5));
        addAndMakeVisible(autoMaster);

        analyse.setButtonText("MESURER LE SIGNAL  ·  8 S");
        analyse.setColour(TextButton::buttonColourId, Colour(0xff3b2b50));
        analyse.setColour(TextButton::textColourOffId, Colour(0xfff4f1fa));
        analyse.onClick = [this]
        {
            processor.requestAnalysis();
            analysisWaiting = true;
            analysisWaitTicks = 0;
            lastAnalysisProgress = 0.0;
            status.setText("En attente du signal audio : lance la lecture pendant 8 secondes…", dontSendNotification);
        };
        addAndMakeVisible(analyse);

        configureLabel(status, "Mesures de niveau et dynamique ; pas de LUFS, true-peak ni analyse tonale.", 9.0f, Colour(0xffcfc7d9), Font::plain);
        glue.setEnabled(false); color.setEnabled(false); bass.setEnabled(false); air.setEnabled(false);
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
        moduleTitle("ANALYSE DU NIVEAU / DYNAMIQUE", 40, 100, purple);
        g.setColour(muted); g.setFont(FontOptions(9.0f));
        g.drawText("Barres réelles du signal entrant · échelle indicative de -60 à 0 dBFS", 40, 121, full-32, 16, Justification::centredLeft);
        auto liveMeter = [&](int y, const String& label, float db, Colour c)
        {
            const int x=120, barW=full-190;
            const float amount=jlimit(0.0f,1.0f,(db+60.0f)/60.0f);
            g.setColour(muted); g.setFont(FontOptions(9.0f));
            g.drawText(label, 40, y-3, 74, 14, Justification::centredLeft);
            g.setColour(Colour(0xff262131));
            g.fillRoundedRectangle((float)x,(float)y,(float)barW,8.0f,4.0f);
            g.setColour(c);
            g.fillRoundedRectangle((float)x,(float)y,(float)(barW*amount),8.0f,4.0f);
            g.setColour(muted); g.setFont(FontOptions(8.0f));
            g.drawText(String(db,1)+" dBFS", x+barW+8, y-3, 70, 14, Justification::centredLeft);
        };
        liveMeter(148, "RMS", processor.inputRms.load(), purple);
        liveMeter(174, "CRÊTE", processor.inputPeak.load(), Colour(0xff65d9c7));

        moduleTitle("INPUT GAIN", 40, 278, purple);
        moduleTitle("DYNAMIQUE  /  EN RÉVISION", margin+col+gap+16, 278, Colour(0xff79a8f3));
        moduleTitle("STEREO", 40, 402, Colour(0xff65d9c7));
        moduleTitle("SATURATION  /  EN RÉVISION", margin+col+gap+16, 402, Colour(0xfff29a61));
        moduleTitle("OUTPUT", 40, 526, Colour(0xffef7489));
        moduleTitle("EQ  /  EN RÉVISION", margin+col+gap+16, 526, Colour(0xffb3d77a));
        g.setColour(muted); g.setFont(FontOptions(9.0f));
        g.drawText("GAIN D'ENTRÉE", 40, 355, 120, 14, Justification::centredLeft);
        g.drawText("Inactif jusqu'à reconstruction et validation DSP", margin+col+gap+16, 345, col-32, 14, Justification::centredLeft);
        g.drawText("LARGEUR MID / SIDE", 40, 479, 140, 14, Justification::centredLeft);
        g.drawText("Inactif jusqu'à reconstruction et validation DSP", margin+col+gap+16, 469, col-32, 14, Justification::centredLeft);
        g.drawText("GAIN DE SORTIE", 40, 603, 120, 14, Justification::centredLeft);
        g.drawText("Bass / Air inactifs : filtres à reconstruire", margin+col+gap+16, 593, col-32, 14, Justification::centredLeft);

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
        const int rightX=margin+col+gap;
        input.setBounds(margin+12, 286, 132, 84);
        width.setBounds(margin+12, 410, 132, 84);
        output.setBounds(margin+12, 534, 132, 84);
        glue.setBounds(rightX+12, 286, 132, 84);
        color.setBounds(rightX+12, 410, 132, 84);
        bass.setBounds(rightX+8, 534, 132, 84);
        air.setBounds(rightX+col-140, 534, 132, 84);
        analyse.setBounds(40, 198, 220, 30);
        status.setBounds(276, 198, full-300, 30);
        progress.setBounds(276, 232, full-300, 10);
        metrics.setBounds(40, 674, full-80, 18);
    }

private:
    Processor& processor;
    PremiumLookAndFeel premiumLookAndFeel;
    Label brand, subtitle, session, status, metrics;
    Slider input, width, output, glue, color, bass, air;
    TextButton bypass, autoMaster, analyse;
    double progressValue = 0.0;
    ProgressBar progress { progressValue };
    bool analysisWaiting = false;
    int analysisWaitTicks = 0;
    double lastAnalysisProgress = 0.0;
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
        metrics.setText("IN  RMS "+String(inRms,1)+" dBFS / PEAK "+String(inPeak,1)
            +"     OUT  RMS "+String(outRms,1)+" dBFS / PEAK "+String(outPeak,1)
            +"     CORR  "+String(corr,2),dontSendNotification);

        if (processor.analysisComplete.exchange(false))
        {
            analysisWaiting = false;
            const float rmsDb = processor.analysisRmsDb.load();
            const float peakDb = processor.analysisPeakDb.load();
            const float crestDb = processor.analysisCrestDb.load();
            String advice;
            if (rmsDb < -80.0f)
                advice = "Signal presque silencieux : vérifie la source et le routage.";
            else if (peakDb > -1.0f)
                advice = "Pics proches de 0 : baisse le gain d'entrée.";
            else if (crestDb < 6.0f)
                advice = "Signal dense : n'ajoute pas de compression sans A/B égalisé.";
            else if (crestDb > 14.0f)
                advice = "Pics marqués : vérifie les transitoires avant compression.";
            else
                advice = "Pas de correction dynamique évidente.";
            status.setText("RMS "+String(rmsDb,1)+" · Pic "+String(peakDb,1)
                +" · Crest "+String(crestDb,1)+" dB — "+advice,dontSendNotification);
        }

        if (analysisWaiting)
        {
            const double currentProgress = processor.analysisProgress.load();
            if (currentProgress > lastAnalysisProgress + 0.000001)
            {
                lastAnalysisProgress = currentProgress;
                analysisWaitTicks = 0;
            }
            else if (++analysisWaitTicks > 45)
            {
                const bool hadStarted = processor.analysisRunning.load() || currentProgress > 0.0;
                processor.cancelAnalysis();
                analysisWaiting = false;
                status.setText(hadStarted
                    ? "Lecture interrompue avant la fin. Relance pour terminer l'analyse."
                    : "Aucun signal reçu. Lance la lecture puis relance l'analyse.",
                    dontSendNotification);
            }
        }
        repaint();
    }
};

AudioProcessorEditor* Processor::createEditor() { return new Editor(*this); }
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new MonMaster::Processor();
}
