#include "PluginProcessor.h"

using APVTS = juce::AudioProcessorValueTreeState;

APVTS::ParameterLayout PepeuAmpProcessor::createLayout()
{
    using FP = juce::AudioParameterFloat;
    using juce::NormalisableRange;
    std::vector<std::unique_ptr<juce::RangedAudioParameter>> p;

    // Valores padrão = ponto de partida "Pepeu": crunch brilhante, médio presente, pouco reverb de mola
    p.push_back (std::make_unique<FP> (juce::ParameterID { "gain", 1 },     "Gain (dB)",     NormalisableRange<float> (0.f, 40.f, 0.1f), 24.f));
    p.push_back (std::make_unique<FP> (juce::ParameterID { "bass", 1 },     "Grave (dB)",    NormalisableRange<float> (-12.f, 12.f, 0.1f), -1.f));
    p.push_back (std::make_unique<FP> (juce::ParameterID { "mid", 1 },      "Médio (dB)",    NormalisableRange<float> (-12.f, 12.f, 0.1f), 4.f));
    p.push_back (std::make_unique<FP> (juce::ParameterID { "treble", 1 },   "Agudo (dB)",    NormalisableRange<float> (-12.f, 12.f, 0.1f), 4.f));
    p.push_back (std::make_unique<FP> (juce::ParameterID { "presence", 1 }, "Presença (dB)", NormalisableRange<float> (-12.f, 12.f, 0.1f), 3.f));
    p.push_back (std::make_unique<FP> (juce::ParameterID { "reverb", 1 },   "Reverb",        NormalisableRange<float> (0.f, 1.f, 0.01f), 0.18f));
    p.push_back (std::make_unique<FP> (juce::ParameterID { "output", 1 },   "Saída (dB)",    NormalisableRange<float> (-24.f, 12.f, 0.1f), -8.f));

    return { p.begin(), p.end() };
}

PepeuAmpProcessor::PepeuAmpProcessor()
    : AudioProcessor (BusesProperties()
                          .withInput  ("Input",  juce::AudioChannelSet::stereo(), true)
                          .withOutput ("Output", juce::AudioChannelSet::stereo(), true)),
      apvts (*this, nullptr, "PARAMS", createLayout())
{
}

bool PepeuAmpProcessor::isBusesLayoutSupported (const BusesLayout& l) const
{
    auto out = l.getMainOutputChannelSet();
    if (out != juce::AudioChannelSet::mono() && out != juce::AudioChannelSet::stereo())
        return false;
    return out == l.getMainInputChannelSet();
}

void PepeuAmpProcessor::prepareToPlay (double sampleRate, int samplesPerBlock)
{
    sr = sampleRate;
    juce::dsp::ProcessSpec spec { sampleRate, (juce::uint32) samplesPerBlock,
                                  (juce::uint32) juce::jmax (1, getTotalNumOutputChannels()) };

    for (auto* f : { &inHPF, &preMid, &lowShelf, &midPeak, &highShelf, &presence, &cabLP, &cabHPF })
    {
        f->prepare (spec);
        f->reset();
    }

    oversampling.initProcessing ((size_t) samplesPerBlock);
    oversampling.reset();
    setLatencySamples ((int) oversampling.getLatencyInSamples());

    reverb.prepare (spec);
    reverb.reset();

    driveSmooth.reset (sampleRate, 0.03);
    outSmooth.reset (sampleRate, 0.03);
    driveSmooth.setCurrentAndSetTargetValue (juce::Decibels::decibelsToGain (apvts.getRawParameterValue ("gain")->load()));
    outSmooth.setCurrentAndSetTargetValue (juce::Decibels::decibelsToGain (apvts.getRawParameterValue ("output")->load()));

    updateFilters();
}

void PepeuAmpProcessor::updateFilters()
{
    auto get = [this] (const char* id) { return apvts.getRawParameterValue (id)->load(); };

    const float bass = get ("bass"), mid = get ("mid"), treble = get ("treble"), pres = get ("presence");
    const float oversampledSr = (float) sr;

    *inHPF.state     = *Coeffs::makeHighPass (sr, 90.0f, 0.707f);
    // Empurra os médios (~800 Hz) antes da saturação: mordida típica de guitarra de 70s
    *preMid.state    = *Coeffs::makePeakFilter (sr, 800.0f, 0.8f, juce::Decibels::decibelsToGain (5.0f));
    *lowShelf.state  = *Coeffs::makeLowShelf  (sr, 120.0f, 0.707f, juce::Decibels::decibelsToGain (bass));
    *midPeak.state   = *Coeffs::makePeakFilter (sr, 900.0f, 0.9f,  juce::Decibels::decibelsToGain (mid));
    *highShelf.state = *Coeffs::makeHighShelf (sr, 3200.0f, 0.707f, juce::Decibels::decibelsToGain (treble));
    *presence.state  = *Coeffs::makeHighShelf (sr, 5500.0f, 0.707f, juce::Decibels::decibelsToGain (pres));
    // "Caixa" simplificada: corta o fizz acima de ~6.5 kHz e o subgrave
    *cabLP.state     = *Coeffs::makeLowPass   (sr, juce::jmin (6500.0f, oversampledSr * 0.45f), 0.8f);
    *cabHPF.state    = *Coeffs::makeHighPass  (sr, 70.0f, 0.707f);

    juce::dsp::Reverb::Parameters rp;
    const float mix = get ("reverb");
    rp.roomSize   = 0.28f;   // sala curta, lembra reverb de mola
    rp.damping    = 0.55f;
    rp.wetLevel   = mix * 0.45f;
    rp.dryLevel   = 1.0f - mix * 0.2f;
    rp.width      = 1.0f;
    rp.freezeMode = 0.0f;
    reverb.setParameters (rp);

    driveSmooth.setTargetValue (juce::Decibels::decibelsToGain (get ("gain")));
    outSmooth.setTargetValue   (juce::Decibels::decibelsToGain (get ("output")));
}

void PepeuAmpProcessor::processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&)
{
    juce::ScopedNoDenormals noDenormals;
    const int numIn = getTotalNumInputChannels();
    const int numOut = getTotalNumOutputChannels();
    const int n = buffer.getNumSamples();

    for (int ch = numIn; ch < numOut; ++ch)
        buffer.clear (ch, 0, n);

    updateFilters();

    juce::dsp::AudioBlock<float> block (buffer);
    juce::dsp::ProcessContextReplacing<float> ctx (block);

    // 1) pré-filtros
    inHPF.process (ctx);
    preMid.process (ctx);

    // 2) ganho de entrada (suavizado)
    for (int i = 0; i < n; ++i)
    {
        const float g = driveSmooth.getNextValue();
        for (int ch = 0; ch < buffer.getNumChannels(); ++ch)
            buffer.getWritePointer (ch)[i] *= g;
    }

    // 3) saturação assimétrica com oversampling (válvula "suja", harmônicos pares e ímpares)
    auto up = oversampling.processSamplesUp (block);
    constexpr float bias = 0.18f;
    const float biasOffset = std::tanh (bias);
    for (size_t ch = 0; ch < up.getNumChannels(); ++ch)
    {
        auto* d = up.getChannelPointer (ch);
        for (size_t i = 0; i < up.getNumSamples(); ++i)
        {
            const float x = d[i];
            // estágio 1 suave + estágio 2 mais duro = crunch saturado mas ainda com ataque
            float y = std::tanh (x + bias) - biasOffset;
            y = std::tanh (y * 2.2f) * 0.8f;
            d[i] = y;
        }
    }
    oversampling.processSamplesDown (block);

    // 4) EQ (stack de tons) + caixa
    lowShelf.process (ctx);
    midPeak.process (ctx);
    highShelf.process (ctx);
    presence.process (ctx);
    cabHPF.process (ctx);
    cabLP.process (ctx);

    // 5) reverb
    reverb.process (ctx);

    // 6) volume de saída
    for (int i = 0; i < n; ++i)
    {
        const float g = outSmooth.getNextValue();
        for (int ch = 0; ch < buffer.getNumChannels(); ++ch)
            buffer.getWritePointer (ch)[i] *= g;
    }
}

juce::AudioProcessorEditor* PepeuAmpProcessor::createEditor()
{
    return new juce::GenericAudioProcessorEditor (*this);
}

void PepeuAmpProcessor::getStateInformation (juce::MemoryBlock& destData)
{
    if (auto xml = apvts.copyState().createXml())
        copyXmlToBinary (*xml, destData);
}

void PepeuAmpProcessor::setStateInformation (const void* data, int sizeInBytes)
{
    if (auto xml = getXmlFromBinary (data, sizeInBytes))
        if (xml->hasTagName (apvts.state.getType()))
            apvts.replaceState (juce::ValueTree::fromXml (*xml));
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new PepeuAmpProcessor();
}
