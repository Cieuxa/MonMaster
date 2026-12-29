#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_dsp/juce_dsp.h>

using namespace juce;

namespace MonMaster
{
enum Param { Input, Width, Output, Bypass, ParamCount };
static constexpr const char* ids[] = { "input", "width", "output", "bypass" };

static AudioProcessorValueTreeState::ParameterLayout makeParameters()
{
    AudioProcessorValueTreeState::ParameterLayout p;
    p.add(std::make_unique<AudioParameterFloat>(ParameterID{ids[Input], 1}, "Input",
        NormalisableRange<float>(-12.0f, 12.0f, 0.1f), 0.0f, "dB"));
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
            .withOutput("Output", AudioChannelSet::stereo(), true))
    {
    }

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
        inputPeak.store(-100.0f);
        outputPeak.store(-100.0f);
        inputRms.store(-100.0f);
        outputRms.store(-100.0f);
    }

    void releaseResources() override
    {
        analysisRunning.store(false);
    }

    void reset() override
    {
        analysisRunning.store(false);
        analysisProgress.store(0.0f);
    }

    void requestAnalysis()
    {
        analysisRequested.store(true);
    }

    void processBlock(AudioBuffer<float>& buffer, MidiBuffer&) override
    {
        ScopedNoDenormals noDenormals;
        const int channels = buffer.getNumChannels();
        const int samples = buffer.getNumSamples();
        if (channels == 0 || samples == 0)
            return;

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
        const float width = state.getRawParameterValue(ids[Width])->load() * 0.01f;
        const bool bypass = state.getRawParameterValue(ids[Bypass])->load() > 0.5f;

        double inSum = 0.0, outSum = 0.0;
        double corrLR = 0.0, corrLL = 0.0, corrRR = 0.0;
        float inPk = 0.0f, outPk = 0.0f;
        const float lowCoefficient = 1.0f - std::exp(-MathConstants<float>::twoPi * 150.0f / (float)sampleRate);

        for (int i = 0; i < samples; ++i)
        {
            float left = inputChannels > 0 ? buffer.getSample(0, i) : 0.0f;
            float right = inputChannels > 1 ? buffer.getSample(1, i) : left;
            const float mono = 0.5f * (left + right);

            inSum += inputChannels > 1 ? 0.5 * ((double)left * left + (double)right * right)
                                       : (double)left * left;
            inPk = jmax(inPk, std::abs(left), std::abs(right));

            if (analysisRunning.load())
            {
                analysisSumSquares += inputChannels > 1
                    ? 0.5 * ((double)left * left + (double)right * right)
                    : (double)left * left;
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
                else
                    analysisProgress.store((float)analysisSamples / (float)targetSamples);
            }

            if (!bypass)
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

            outSum += inputChannels > 1 ? 0.5 * ((double)left * left + (double)right * right)
                                        : (double)left * left;
            outPk = jmax(outPk, std::abs(left), std::abs(right));
            corrLR += (double)left * right;
            corrLL += (double)left * left;
            corrRR += (double)right * right;

            if (inputChannels > 0) buffer.setSample(0, i, left);
            if (inputChannels > 1) buffer.setSample(1, i, right);
        }

        const float inRmsValue = (float)std::sqrt(inSum / (double)samples);
        const float outRmsValue = (float)std::sqrt(outSum / (double)samples);
        inputRms.store(Decibels::gainToDecibels(inRmsValue));
        outputRms.store(Decibels::gainToDecibels(outRmsValue));
        inputPeak.store(Decibels::gainToDecibels(jmax(inPk, 1.0e-9f)));
        outputPeak.store(Decibels::gainToDecibels(jmax(outPk, 1.0e-9f)));
        correlation.store((float)(corrLR / std::sqrt(jmax(corrLL * corrRR, 1.0e-24))));
    }

    void getStateInformation(MemoryBlock& dest) override
    {
        if (auto xml = state.copyState().createXml())
            copyXmlToBinary(*xml, dest);
    }

    void setStateInformation(const void* data, int size) override
    {
        if (auto xml = getXmlFromBinary(data, size))
            if (xml->hasTagName(state.state.getType()))
                state.replaceState(ValueTree::fromXml(*xml));
    }

    AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }

private:
    double sampleRate = 44100.0;
    double analysisSumSquares = 0.0, analysisLowSquares = 0.0;
    int analysisSamples = 0;
    float analysisPeakLinear = 0.0f, analysisLowState = 0.0f;

    void resetAnalysis()
    {
        analysisSumSquares = analysisLowSquares = 0.0;
        analysisSamples = 0;
        analysisPeakLinear = analysisLowState = 0.0f;
        analysisRunning.store(false);
        analysisRequested.store(false);
        analysisProgress.store(0.0f);
        analysisComplete.store(false);
    }
};

class Editor final : public AudioProcessorEditor, private Timer
{
public:
    explicit Editor(Processor& p) : AudioProcessorEditor(p), processor(p)
    {
        setSize(760, 620);
        setResizable(true, true);
        setResizeLimits(620, 520, 1100, 850);

        title.setText("MONMASTER", dontSendNotification);
        title.setFont(FontOptions(30.0f, Font::bold));
        title.setColour(Label::textColourId, Colour(0xfff4f1fa));
        addAndMakeVisible(title);

        subtitle.setText("MASTERING • CONTROL ROOM", dontSendNotification);
        subtitle.setFont(FontOptions(12.0f, Font::bold));
        subtitle.setColour(Label::textColourId, Colour(0xffad8be3));
        addAndMakeVisible(subtitle);

        addControl(input, inputLabel, "INPUT TRIM", Input, -12.0, 12.0, " dB");
        addControl(width, widthLabel, "STEREO WIDTH", Width, 0.0, 150.0, " %");
        addControl(output, outputLabel, "OUTPUT TRIM", Output, -12.0, 12.0, " dB");

        bypass.setButtonText("BYPASS");
        bypassAttachment = std::make_unique<AudioProcessorValueTreeState::ButtonAttachment>(
            processor.state, ids[Bypass], bypass);
        addAndMakeVisible(bypass);

        analyse.setButtonText("ANALYSER LE PASSAGE (8 s)");
        analyse.onClick = [this]
        {
            processor.requestAnalysis();
            status.setText("Analyse en cours : lecture du signal d'entrée pendant 8 secondes…", dontSendNotification);
        };
        addAndMakeVisible(analyse);

        addAndMakeVisible(status);
        status.setColour(Label::textColourId, Colour(0xffd0c8dc));
        status.setJustificationType(Justification::centredLeft);

        addAndMakeVisible(progress);
        progress.setRange(0.0, 1.0);
        progress.setTextBoxStyle(ProgressBar::TextBoxRight, false, 70, 20);

        addAndMakeVisible(meters);
        meters.setColour(Label::textColourId, Colour(0xfff4f1fa));
        meters.setJustificationType(Justification::centredLeft);
        startTimerHz(12);
    }

    ~Editor() override
    {
        stopTimer();
    }

    void paint(Graphics& g) override
    {
        g.fillAll(Colour(0xff111019));
        g.setColour(Colour(0xff211d2b));
        g.fillRoundedRectangle(18.0f, 18.0f, (float)getWidth() - 36.0f, 92.0f, 14.0f);
        g.setColour(Colour(0xff30283f));
        g.fillRoundedRectangle(18.0f, 126.0f, (float)getWidth() - 36.0f, 210.0f, 14.0f);
        g.fillRoundedRectangle(18.0f, 350.0f, (float)getWidth() - 36.0f, (float)getHeight() - 368.0f, 14.0f);
        g.setColour(Colour(0xffad8be3));
        g.setFont(FontOptions(13.0f, Font::bold));
        g.drawText("TRAITEMENT MANUEL", 36, 138, getWidth() - 72, 22, Justification::centredLeft);
        g.drawText("ANALYSE DU SIGNAL", 36, 362, getWidth() - 72, 22, Justification::centredLeft);
        g.setColour(Colour(0xffa9a2b3));
        g.setFont(FontOptions(11.0f));
        g.drawText("Valeurs neutres par défaut : 0 dB / 100 % / 0 dB. Aucun effet de mastering automatique.",
                   30, getHeight() - 30, getWidth() - 60, 18, Justification::centred);
    }

    void resized() override
    {
        auto area = getLocalBounds().reduced(30);
        title.setBounds(area.removeFromTop(42));
        subtitle.setBounds(area.removeFromTop(24));
        area.removeFromTop(45);
        auto controlsArea = area.removeFromTop(170);
        const int colWidth = controlsArea.getWidth() / 3;
        inputLabel.setBounds(controlsArea.getX(), controlsArea.getY(), colWidth, 24);
        widthLabel.setBounds(controlsArea.getX() + colWidth, controlsArea.getY(), colWidth, 24);
        outputLabel.setBounds(controlsArea.getX() + 2 * colWidth, controlsArea.getY(), colWidth, 24);
        input.setBounds(controlsArea.getX() + 8, controlsArea.getY() + 30, colWidth - 16, 110);
        width.setBounds(controlsArea.getX() + colWidth + 8, controlsArea.getY() + 30, colWidth - 16, 110);
        output.setBounds(controlsArea.getX() + 2 * colWidth + 8, controlsArea.getY() + 30, colWidth - 16, 110);
        bypass.setBounds(36, 310, 110, 26);
        analyse.setBounds(36, 390, 240, 34);
        progress.setBounds(36, 438, getWidth() - 72, 24);
        status.setBounds(36, 472, getWidth() - 72, 30);
        meters.setBounds(36, 510, getWidth() - 72, 50);
    }

private:
    Processor& processor;
    Label title, subtitle, inputLabel, widthLabel, outputLabel, status, meters;
    Slider input, width, output;
    TextButton analyse, bypass;
    double progressValue = 0.0;
    ProgressBar progress { progressValue };
    std::unique_ptr<AudioProcessorValueTreeState::SliderAttachment> inputAttachment, widthAttachment, outputAttachment;
    std::unique_ptr<AudioProcessorValueTreeState::ButtonAttachment> bypassAttachment;

    void addControl(Slider& slider, Label& label, const String& name, int parameter,
                    double minimum, double maximum, const String& suffix)
    {
        label.setText(name, dontSendNotification);
        label.setColour(Label::textColourId, Colour(0xffe6dff0));
        label.setJustificationType(Justification::centred);
        label.setFont(FontOptions(11.0f, Font::bold));
        addAndMakeVisible(label);

        slider.setSliderStyle(Slider::RotaryHorizontalVerticalDrag);
        slider.setTextBoxStyle(Slider::TextBoxBelow, false, 76, 20);
        slider.setRange(minimum, maximum, 0.1);
        slider.setTextValueSuffix(suffix);
        slider.setColour(Slider::rotarySliderFillColourId, Colour(0xffad8be3));
        slider.setColour(Slider::rotarySliderOutlineColourId, Colour(0xff49415d));
        slider.setColour(Slider::thumbColourId, Colour(0xfff4f1fa));
        slider.setColour(Slider::textBoxTextColourId, Colour(0xfff4f1fa));
        slider.setColour(Slider::textBoxBackgroundColourId, Colour(0xff17141f));
        slider.setColour(Slider::textBoxOutlineColourId, Colour(0xff49415d));
        addAndMakeVisible(slider);

        auto attachment = std::make_unique<AudioProcessorValueTreeState::SliderAttachment>(
            processor.state, ids[parameter], slider);
        if (parameter == Input) inputAttachment = std::move(attachment);
        if (parameter == Width) widthAttachment = std::move(attachment);
        if (parameter == Output) outputAttachment = std::move(attachment);
    }

    void timerCallback() override
    {
        progressValue = processor.analysisProgress.load();
        const float inRms = processor.inputRms.load();
        const float inPeak = processor.inputPeak.load();
        const float outRms = processor.outputRms.load();
        const float outPeak = processor.outputPeak.load();
        const float corr = processor.correlation.load();
        meters.setText("ENTRÉE  RMS " + String(inRms, 1) + " dBFS   PEAK " + String(inPeak, 1)
            + " dBFS\nSORTIE  RMS " + String(outRms, 1) + " dBFS   PEAK " + String(outPeak, 1)
            + " dBFS   CORRÉLATION " + String(corr, 2), dontSendNotification);

        if (processor.analysisComplete.exchange(false))
        {
            status.setText("Analyse terminée — RMS " + String(processor.analysisRmsDb.load(), 1)
                + " dBFS ; crête échantillon " + String(processor.analysisPeakDb.load(), 1)
                + " dBFS. Ce n'est pas une mesure LUFS ni true-peak.", dontSendNotification);
        }
        progress.repaint();
    }
};

AudioProcessorEditor* Processor::createEditor()
{
    return new Editor(*this);
}
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new MonMaster::Processor();
}
