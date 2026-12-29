#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_dsp/juce_dsp.h>
using namespace juce;

namespace MM {
static constexpr auto version = "0.5.0";
enum { Spectral, Glue, Detail, Color, Width, Bass, Air, Clip, Limiter, Mode, Bypass, ParamCount };
static const char* ids[] = { "spectral", "glue", "detail", "color", "width", "bass", "air", "clip", "limiter", "mode", "bypass" };

static AudioProcessorValueTreeState::ParameterLayout makeParams()
{
    AudioProcessorValueTreeState::ParameterLayout p;
    auto f = [&p](const char* id, const char* name, float lo, float hi, float def, const char* unit = "")
    {
        p.add(std::make_unique<AudioParameterFloat>(ParameterID{id, 1}, name,
            NormalisableRange<float>(lo, hi, 0.1f), def, AudioParameterFloatAttributes().withLabel(unit)));
    };
    f(ids[Spectral], "Spectral", 0, 100, 0, "%");
    f(ids[Glue], "Glue", 0, 100, 0, "%");
    f(ids[Detail], "Detail", 0, 100, 0, "%");
    f(ids[Color], "Color", 0, 100, 0, "%");
    f(ids[Width], "Width", 50, 150, 100, "%");
    f(ids[Bass], "Bass", -6, 6, 0, "dB");
    f(ids[Air], "Air", -6, 6, 0, "dB");
    f(ids[Clip], "Clip", 0, 100, 0, "%");
    f(ids[Limiter], "Limiter", 0, 12, 0, "dB");
    p.add(std::make_unique<AudioParameterChoice>(ParameterID{ids[Mode],1}, "Mode",
        StringArray{"CLEAN","PUNCHY","ACOUSTIC","CLIP"}, 0));
    p.add(std::make_unique<AudioParameterBool>(ParameterID{ids[Bypass],1}, "Bypass", false));
    return p;
}

struct Processor final : AudioProcessor
{
    AudioProcessorValueTreeState state{*this, nullptr, "MONMASTER", makeParams()};
    dsp::ProcessorDuplicator<dsp::IIR::Filter<float>, dsp::IIR::Coefficients<float>> low, high;
    double sampleRate = 44100.0;
    float compEnv = 0.0f, limiterEnv = 1.0f, lowStateL = 0.0f, lowStateR = 0.0f;
    std::atomic<float> rmsDb{-80.0f}, peakDb{-80.0f}, stereoPct{100.0f}, dynamicRange{0.0f};
    std::atomic<bool> analysisRequested{false}, analysisReady{false};
    std::atomic<float> analysisRms{-80.0f}, analysisPeak{0.0f}, analysisLow{0.0f};
    double anaSum = 0.0, anaLow = 0.0;
    float anaPeak = 0.0f;
    int anaSamples = 0, anaRemaining = 0;
    float blockRms = 0.0f;
    float abSnapshots[2][10]{};
    bool abSnapshotValid[2]{false, false};
    int abActiveSnapshot = 0;

    Processor() : AudioProcessor(BusesProperties().withInput("Input", AudioChannelSet::stereo(), true)
        .withOutput("Output", AudioChannelSet::stereo(), true)) {}
    float value(int i) const { return state.getRawParameterValue(ids[i])->load(); }
    void prepareToPlay(double sr, int) override
    {
        sampleRate = sr;
        dsp::ProcessSpec spec{sr, 2048, 2};
        low.prepare(spec); high.prepare(spec);
        reset();
    }
    void reset() { compEnv = 0; limiterEnv = 1; lowStateL = lowStateR = 0; }
    void releaseResources() override { reset(); }
    bool isBusesLayoutSupported(const BusesLayout& b) const override
    {
        const auto input = b.getMainInputChannelSet();
        const auto output = b.getMainOutputChannelSet();
        const bool supportedInput = input == AudioChannelSet::mono() || input == AudioChannelSet::stereo();
        const bool supportedOutput = output == AudioChannelSet::mono() || output == AudioChannelSet::stereo();
        return supportedInput && output == input && getBusCount(true) == 1 && getBusCount(false) == 1;
    }
    void requestAnalysis()
    {
        analysisReady.store(false);
        analysisRequested.store(true);
    }
    void applyAutoSettings()
    {
        const float r = analysisRms.load();
        if (r < -55.0f) return;
        const int mode = (int)value(Mode);
        const float lowRatio = analysisLow.load();
        const float glue[] = {28, 48, 18, 38};
        const float detail[] = {35, 62, 28, 50};
        const float color[] = {8, 22, 5, 28};
        const float clip[] = {0, 0, 0, 0};
        auto set = [this](int i, float v)
        {
            if (auto* p = state.getParameter(ids[i]))
                p->setValueNotifyingHost(p->convertTo0to1(v));
        };
        set(Bass, jlimit(-3.0f, 3.0f, (0.32f - lowRatio) * 9.0f));
        set(Air, mode == 2 ? 0.4f : 1.0f);
        set(Glue, glue[mode]); set(Detail, detail[mode]); set(Color, color[mode]);
        set(Width, mode == 2 ? 104.0f : 110.0f);
        set(Clip, clip[mode]);
        const float measuredPeakDb = Decibels::gainToDecibels(jmax(analysisPeak.load(), 1.0e-7f));
        set(Limiter, jlimit(0.0f, 3.0f, -6.0f - measuredPeakDb));
    }

    void processBlock(AudioBuffer<float>& buffer, MidiBuffer&) override
    {
        ScopedNoDenormals noDenormals;
        const int n = buffer.getNumSamples();
        const int channels = buffer.getNumChannels();
        if (n == 0 || channels == 0) return;
        auto* l = buffer.getWritePointer(0);
        auto* r = channels > 1 ? buffer.getWritePointer(1) : l;
        if (analysisRequested.exchange(false))
        {
            anaSum = anaLow = 0.0; anaPeak = 0.0f; anaSamples = 0;
            anaRemaining = (int)(sampleRate * 8.0);
            analysisReady.store(false);
        }
        if (anaRemaining > 0)
        {
            const float k = 1.0f - std::exp(-MathConstants<float>::twoPi * 140.0f / (float)sampleRate);
            for (int i=0;i<n;++i)
            {
                const float m = 0.5f * (l[i] + r[i]);
                lowStateL += k * (m - lowStateL);
                anaSum += (double)m*m;
                anaLow += (double)lowStateL*lowStateL;
                anaPeak = jmax(anaPeak, std::abs(l[i]), std::abs(r[i]));
                ++anaSamples;
            }
            anaRemaining -= n;
            if (anaRemaining <= 0)
            {
                analysisRms.store((float)Decibels::gainToDecibels((float)std::sqrt(anaSum / jmax(1, anaSamples))));
                analysisPeak.store(anaPeak);
                analysisLow.store((float)(anaLow / jmax(1.0, anaSum)));
                analysisReady.store(true);
            }
        }
        if (value(Bypass) > 0.5f) { updateMeters(buffer); return; }

        using Coeff = dsp::IIR::ArrayCoefficients<float>;
        *low.state = Coeff::makeLowShelf(sampleRate, 110.0, 0.707, Decibels::decibelsToGain(value(Bass)));
        *high.state = Coeff::makeHighShelf(sampleRate, 10500.0, 0.707, Decibels::decibelsToGain(value(Air)));
        dsp::AudioBlock<float> block(buffer);
        dsp::ProcessContextReplacing<float> ctx(block);
        low.process(ctx); high.process(ctx);

        const float glue = value(Glue) * 0.01f;
        const float detail = value(Detail) * 0.01f;
        const float color = value(Color) * 0.01f;
        const float width = value(Width) * 0.01f;
        const float clipAmount = value(Clip) * 0.01f;
        const float outputGain = Decibels::decibelsToGain(value(Limiter));
        const float attack = std::exp(-1.0f / (0.012f * (float)sampleRate));
        const float release = std::exp(-1.0f / (0.16f * (float)sampleRate));
        const float limRelease = std::exp(-1.0f / (0.10f * (float)sampleRate));
        const float ceiling = Decibels::decibelsToGain(-1.0f);
        double sum = 0.0; float peak = 0.0f, sideEnergy = 0.0f, midEnergy = 0.0f;
        for (int i=0;i<n;++i)
        {
            float a=l[i], b=r[i];
            const float detector = jmax(std::abs(a),std::abs(b));
            compEnv = detector + (detector > compEnv ? attack : release) * (compEnv - detector);
            const float over = jmax(0.0f, Decibels::gainToDecibels(jmax(compEnv,1.0e-7f)) + 18.0f);
            const float reduction = glue * jlimit(0.0f, 5.0f, over * (0.16f + detail * 0.08f));
            const float compGain = Decibels::decibelsToGain(-reduction);
            a *= compGain; b *= compGain;
            const float sat = 0.45f * color;
            if (sat > 0.0001f)
            {
                a = (1.0f-sat)*a + sat*(std::tanh(a*1.7f)/1.7f);
                b = (1.0f-sat)*b + sat*(std::tanh(b*1.7f)/1.7f);
            }
            const float mid = 0.5f*(a+b), side = 0.5f*(a-b)*width;
            a = mid+side; b=mid-side;
            a *= outputGain; b *= outputGain;
            if (clipAmount > 0.0001f)
            {
                const float drive = 1.0f + 2.0f * clipAmount;
                const float wetA = std::tanh(a * drive) / std::tanh(drive);
                const float wetB = std::tanh(b * drive) / std::tanh(drive);
                a += clipAmount * (wetA - a);
                b += clipAmount * (wetB - b);
            }
            const float top = jmax(std::abs(a),std::abs(b));
            const float wanted = top > ceiling ? ceiling/top : 1.0f;
            limiterEnv = wanted < limiterEnv ? wanted : wanted + limRelease*(limiterEnv-wanted);
            l[i] = a*limiterEnv; r[i] = b*limiterEnv;
            sum += channels > 1 ? 0.5*((double)l[i]*l[i]+(double)r[i]*r[i]) : (double)l[i]*l[i];
            peak = jmax(peak,std::abs(l[i]),std::abs(r[i]));
            const float m=0.5f*(l[i]+r[i]), s=0.5f*(l[i]-r[i]);
            midEnergy += m*m; sideEnergy += s*s;
        }
        const float rms = (float)std::sqrt(sum / (double)n);
        blockRms = rms;
        rmsDb.store(Decibels::gainToDecibels(rms));
        peakDb.store(Decibels::gainToDecibels(peak));
        stereoPct.store(100.0f * std::sqrt(sideEnergy / jmax(1.0e-9f, midEnergy)));
        dynamicRange.store(Decibels::gainToDecibels(peak) - Decibels::gainToDecibels(rms));
    }
    void updateMeters(const AudioBuffer<float>& b)
    {
        double s=0; float p=0;
        const int channels = b.getNumChannels();
        for(int c=0;c<channels;++c) for(int i=0;i<b.getNumSamples();++i)
        { const float x=b.getSample(c,i); s+=x*x; p=jmax(p,std::abs(x)); }
        rmsDb.store(Decibels::gainToDecibels((float)std::sqrt(s/jmax(1,channels*b.getNumSamples()))));
        peakDb.store(Decibels::gainToDecibels(p));
    }
    const String getName() const override { return "MonMaster"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const String getProgramName(int) override { return {}; }
    void changeProgramName(int,const String&) override {}
    void getStateInformation(MemoryBlock& d) override
    { if(auto xml=state.copyState().createXml()) copyXmlToBinary(*xml,d); }
    void setStateInformation(const void* d,int s) override
    { if(auto xml=getXmlFromBinary(d,s)) state.replaceState(ValueTree::fromXml(*xml)); }
    AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
};

struct Look final : LookAndFeel_V4
{
    Colour bg{0xff100d1c}, panel{0xff211d2b}, edge{0xff49415d}, violet{0xffa77bdf}, green{0xff54d68a}, white{0xfff5f2fa};
    Look()
    {
        setColour(Slider::rotarySliderFillColourId, violet);
        setColour(Slider::rotarySliderOutlineColourId, Colour(0xff08070d));
        setColour(Slider::thumbColourId, white);
        setColour(Slider::textBoxTextColourId, white);
        setColour(Slider::textBoxBackgroundColourId, Colour(0xff111019));
        setColour(Slider::textBoxOutlineColourId, edge);
        setColour(ComboBox::backgroundColourId, Colour(0xff15121f));
        setColour(ComboBox::textColourId, white);
        setColour(ComboBox::outlineColourId, edge);
        setColour(TextButton::buttonColourId, Colour(0xff30283f));
        setColour(TextButton::textColourOffId, white);
    }
    void drawRotarySlider(Graphics& g,int x,int y,int w,int h,float pos,float start,float end,Slider&) override
    {
        auto b=Rectangle<float>((float)x+5,(float)y+5,(float)w-10,(float)h-10);
        auto d=b.reduced(5); auto c=d.getCentre(); float rad=jmin(d.getWidth(),d.getHeight())*0.5f;
        g.setColour(Colour(0xff09080e)); g.fillEllipse(d.expanded(2));
        g.setColour(Colour(0xff56515f)); g.drawEllipse(d,2.0f);
        g.setColour(Colour(0xff302d38)); g.fillEllipse(d.reduced(4));
        Path arc; arc.addCentredArc(c.x,c.y,rad-2,rad-2,0,start,start+(end-start)*pos,true);
        g.setColour(violet); g.strokePath(arc,PathStrokeType(3.0f));
        const float a=start+(end-start)*pos;
        Point<float> p(c.x+std::sin(a)*(rad-8),c.y-std::cos(a)*(rad-8));
        g.setColour(white); g.fillEllipse(p.x-3,p.y-3,6,6);
    }
};

struct Editor final : AudioProcessorEditor, Timer
{
    Processor& proc; Look look;
    Slider controls[9];
    std::unique_ptr<AudioProcessorValueTreeState::SliderAttachment> attachments[9];
    const int paramIds[9]={Spectral,Glue,Detail,Color,Width,Bass,Air,Clip,Limiter};
    const char* labels[9]={"AMOUNT","GLUE","DETAIL","COLOR","WIDTH","BASS","AIR","CLIP","LIMITER"};
    TextButton autoButton{"AUTO MASTER"}, bypassButton{"BYPASS"}, compareButton{"A / B"}, resetButton{"RESET"};
    ComboBox modeBox;
    std::unique_ptr<AudioProcessorValueTreeState::ComboBoxAttachment> modeAttachment;
    String status{"Prêt. Lancez votre morceau et choisissez un mode."};
    bool showB=true;
    Colour purple{0xffa77bdf}, green{0xff54d68a}, white{0xfff5f2fa}, dark{0xff100d1c}, panel{0xff211d2b};
    Editor(Processor& p):AudioProcessorEditor(p),proc(p)
    {
        setLookAndFeel(&look);
        for(int i=0;i<9;++i)
        {
            auto& s=controls[i]; s.setSliderStyle(Slider::RotaryHorizontalVerticalDrag);
            s.setTextBoxStyle(Slider::TextBoxBelow,false,66,18);
            s.setColour(Slider::textBoxTextColourId,white);
            addAndMakeVisible(s);
            attachments[i]=std::make_unique<AudioProcessorValueTreeState::SliderAttachment>(proc.state,MM::ids[paramIds[i]],s);
        }
        modeBox.addItemList({"CLEAN","PUNCHY","ACOUSTIC","CLIP"},1); addAndMakeVisible(modeBox);
        modeAttachment=std::make_unique<AudioProcessorValueTreeState::ComboBoxAttachment>(proc.state,MM::ids[Mode],modeBox);
        autoButton.onClick=[this]{proc.requestAnalysis();status="Analyse en cours : lecture du passage le plus fort (8 secondes)...";};
        bypassButton.onClick=[this]{auto* v=proc.state.getParameter(MM::ids[Bypass]);v->setValueNotifyingHost(v->getValue()<0.5f?1.0f:0.0f);};
        compareButton.onClick=[this]
        {
            if (!proc.abSnapshotValid[0])
            {
                captureSnapshot(0);
                proc.abSnapshotValid[0] = true;
                captureSnapshot(1);
                proc.abSnapshotValid[1] = true;
                proc.abActiveSnapshot = 0;
            }
            captureSnapshot(proc.abActiveSnapshot);
            const int next = 1 - proc.abActiveSnapshot;
            restoreSnapshot(next);
            proc.abActiveSnapshot = next;
            showB = (proc.abActiveSnapshot == 1);
            status = showB ? "Écoute de la version B" : "Écoute de la version A";
            compareButton.setButtonText(showB ? "A / B  •  B" : "A / B  •  A");
            repaint();
        };
        resetButton.onClick=[this]{for(int i=0;i<9;++i){auto* v=proc.state.getParameter(MM::ids[paramIds[i]]);v->setValueNotifyingHost(v->getDefaultValue());}status="Réglages réinitialisés.";};
        for(auto* b:{&autoButton,&bypassButton,&compareButton,&resetButton}) addAndMakeVisible(*b);
        autoButton.setColour(TextButton::buttonColourId,Colour(0xffb52b3c));
        setResizable(true,true); setResizeLimits(680,620,1200,1000); setSize(900,760);
        startTimerHz(15);
    }
    ~Editor() override {setLookAndFeel(nullptr);}
    void captureSnapshot(int slot)
    {
        for (int i = 0; i < 9; ++i)
            proc.abSnapshots[slot][i] = proc.value(paramIds[i]);
        proc.abSnapshots[slot][9] = proc.value(Mode);
    }
    void restoreSnapshot(int slot)
    {
        for (int i = 0; i < 9; ++i)
            if (auto* p = proc.state.getParameter(MM::ids[paramIds[i]]))
                p->setValueNotifyingHost(p->convertTo0to1(proc.abSnapshots[slot][i]));
        if (auto* p = proc.state.getParameter(MM::ids[Mode]))
            p->setValueNotifyingHost(p->convertTo0to1(proc.abSnapshots[slot][9]));
    }
    void timerCallback() override
    {
        if(proc.analysisReady.exchange(false))
        {
            if(proc.analysisRms.load() < -55.0f) status="Signal trop faible : vérifiez l'entrée audio et relancez l'analyse.";
            else {proc.applyAutoSettings();status="Analyse terminée : réglages proposés. Ajustez toujours à l'oreille.";}
        }
        repaint();
    }
    void drawEye(Graphics& g,float x,float y,float w,float h,bool flip)
    {
        Path p; p.startNewSubPath(x,y); p.quadraticTo(x+w*0.5f,y+h*1.12f,x+w,y);
        p.quadraticTo(x+w*0.5f,y-h*0.1f,x,y); p.closeSubPath();
        g.setColour(Colours::black); g.fillPath(p);
        auto inner=p; g.setColour(white); g.fillPath(inner,AffineTransform::scale(0.88f,0.82f,x+w*0.06f,y+h*0.04f));
        g.setColour(Colours::black); g.fillEllipse(x+w*(flip?0.57f:0.25f),y+h*0.28f,w*0.30f,h*0.62f);
        g.setColour(white); g.fillEllipse(x+w*(flip?0.63f:0.31f),y+h*0.38f,w*0.06f,h*0.12f);
    }
    void paint(Graphics& g) override
    {
        g.fillAll(dark);
        for(int i=0;i<12;++i)
        {
            g.setColour(purple.withAlpha(0.025f+(i%3)*0.008f));
            g.drawRoundedRectangle(getLocalBounds().toFloat().reduced((float)i*9),18.0f,2.0f);
        }
        g.setColour(panel); g.fillRoundedRectangle(12,12,getWidth()-24,116,12);
        for (int i = 0; i < 9; ++i)
        {
            const auto bounds = controls[i].getBounds();
            g.setColour(Colour(0xffc9b9dc));
            g.setFont(FontOptions(11.0f, Font::bold));
            g.drawText(labels[i], bounds.getX(), bounds.getY() - 17, bounds.getWidth(), 15, Justification::centred);
        }
        g.setColour(white); g.setFont(FontOptions(26.0f,Font::bold));
        g.drawText("MONMASTER",28,20,260,36,Justification::centredLeft);
        g.setColour(purple); g.setFont(FontOptions(11.0f,Font::bold));
        g.drawText("MASTERING SUITE  •  v"+String(MM::version),30,53,260,18,Justification::centredLeft);
        g.setColour(purple.withAlpha(0.9f));
        g.setFont(FontOptions(12.0f, Font::bold));
        g.drawText("CONTROL ROOM  /  MASTER BUS", getWidth()-300, 30, 260, 24, Justification::centredRight);
        g.setColour(Colour(0xff393146)); g.fillRoundedRectangle(24,78,getWidth()-48,36,8);
        g.setColour(green); g.setFont(FontOptions(12.0f,Font::bold));
        g.drawText("INPUT",34,78,56,36,Justification::centredLeft);
        g.setColour(white); g.drawText(String(proc.rmsDb.load(),1)+" dBFS",90,78,100,36,Justification::centredLeft);
        g.setColour(Colour(0xff09080e)); g.fillRoundedRectangle(194,90,getWidth()-220,10,5);
        g.setColour(green); g.fillRoundedRectangle(194,90,jlimit(0.0f,(float)getWidth()-220,(proc.rmsDb.load()+48.0f)/48.0f*(getWidth()-220)),10,5);
        g.setColour(panel); g.fillRoundedRectangle(20,142,getWidth()-40,130,12);
        g.setColour(white); g.setFont(FontOptions(31.0f,Font::bold|Font::italic));
        g.drawText("MONMASTER",0,145,getWidth(),42,Justification::centred);
        g.setColour(Colour(0xffb9a7ce)); g.setFont(FontOptions(13.0f,Font::italic));
        g.drawText("CHOOSE YOUR MASTERING MODE",0,188,getWidth(),20,Justification::centred);
        g.setColour(white.withAlpha(0.7f)); g.setFont(FontOptions(11.0f));
        g.drawText(status,24,getHeight()-78,getWidth()-48,22,Justification::centred);
        g.setColour(panel); g.fillRoundedRectangle(20,getHeight()-48,getWidth()-40,30,7);
        g.setColour(white.withAlpha(0.75f)); g.setFont(FontOptions(11.0f));
        g.drawText("RMS  "+String(proc.rmsDb.load(),1)+" dBFS     PEAK  "+String(proc.peakDb.load(),1)+" dBFS     DYNAMICS  "+String(proc.dynamicRange.load(),1)+" dB     STEREO  "+String(proc.stereoPct.load(),0)+"%",28,getHeight()-48,getWidth()-56,30,Justification::centred);
        g.setColour(purple.withAlpha(0.7f)); g.setFont(FontOptions(9.0f));
        g.drawText("RMS and sample peak meters only — LUFS / true-peak analysis not implemented yet",22,getHeight()-18,getWidth()-44,14,Justification::centred);
    }
    void resized() override
    {
        auto w=getWidth(); auto top= getHeight();
        modeBox.setBounds(30,218,170,28);
        autoButton.setBounds(220,218,150,28); compareButton.setBounds(380,218,100,28);
        bypassButton.setBounds(w-230,218,95,28); resetButton.setBounds(w-125,218,95,28);
        const int margin=28, cols=3, gap=18;
        const int cell=(w-2*margin-2*gap)/cols;
        const int startY=286;
        const int availableH=top-startY-104;
        const int rowH=availableH/3;
        for(int i=0;i<9;++i)
        {
            const int row=i/3, col=i%3;
            const int x=margin+col*(cell+gap);
            const int y=startY+row*rowH;
            const int knobSize=jmin(cell-22, rowH-28);
            const int knobX=x+(cell-knobSize)/2;
            controls[i].setBounds(knobX, y+4, knobSize, knobSize);
        }
    }
};
AudioProcessorEditor* Processor::createEditor(){return new Editor(*this);}
}

// JUCE requires this factory function in the global namespace.
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new MM::Processor();
}
